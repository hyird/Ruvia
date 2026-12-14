#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <future>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <asio/read_until.hpp>
#include <asio/redirect_error.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <openssl/ssl.h>
#include <tl/expected.hpp>

#include "content_decoding_fixture.h"
#include "http_server_fixture.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/event_loop.h"
#include "ruvia/http1_server_response.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#endif
#include "ruvia/http_client.h"
#include "ruvia/task_scope.h"
#include "worker_task_fixture.h"
namespace origin_routing_tests {

template <typename value_type>
[[nodiscard]] value_type unwrap_client(tl::expected<value_type, ruvia::http_client_failure> result) {
    if (!result) {
        const auto& error = result.error();
        throw ruvia::http_client_error(error.code(), error.message(), error.status(), error.connection_info(), error.request_written(), error.redirect_hops());
    }
    return *std::move(result);
}

inline void check_client(tl::expected<void, ruvia::http_client_failure> result) {
    if (!result) {
        const auto& error = result.error();
        throw ruvia::http_client_error(error.code(), error.message(), error.status(), error.connection_info(), error.request_written(), error.redirect_hops());
    }
}

template <typename observation_type>
concept redirect_hop_exposes_url = requires(observation_type&& observation) { std::forward<observation_type>(observation).target_url(); };

static_assert(!std::is_copy_constructible_v<ruvia::http_client_redirect_hop>);
static_assert(!std::is_move_constructible_v<ruvia::http_client_redirect_hop>);
static_assert(redirect_hop_exposes_url<const ruvia::http_client_redirect_hop&>);
static_assert(!redirect_hop_exposes_url<const ruvia::http_client_redirect_hop>);

using namespace std::chrono_literals;

// What one accepted connection saw: TLS server name and ALPN offer, and the
// Host / :authority of each request in order.
struct observed_connection final {
    std::string server_name_;
    std::string offered_alpn_;
    std::string selected_alpn_;
    std::deque<std::string> authorities_;
    // HTTP/2 RST_STREAM error codes the client sent.
    std::deque<ruvia::http2_error_code> resets_;
    // HTTP/1 request content bytes read before the response.
    std::size_t content_bytes_{0};
    bool closed_{false};
};

// A real TCP or TLS origin on the client's own io_context. HTTP/1 requests
// receive their target as the body; "/hold" waits for release(), "/drain"
// first reads the complete chunked request content, "/early" answers before
// reading any content, and redirect_source_ answers 302 to redirect_location_. A
// TLS connection that negotiated h2 is served by the sans-I/O HTTP/2 core, and
// an HTTP/1 Upgrade request is switched with 101 and echoes its bytes.
class routing_peer final {
public:
    routing_peer(asio::io_context& io, asio::ssl::context* tls, std::string_view address = "127.0.0.1") :
        acceptor_(io, {asio::ip::make_address(address), 0}),
        gate_(io),
        tls_(tls) {
        gate_.expires_at(asio::steady_timer::time_point::max());
        if (tls_ != nullptr) {
            SSL_CTX_set_alpn_select_cb(tls_->native_handle(), select_alpn, nullptr);
        }
        ++active_;
        asio::co_spawn(io, accept(), asio::detached);
    }

    [[nodiscard]] std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }
    void release() {
        gate_.expires_at(asio::steady_timer::time_point::min());
    }
    void stop() {
        std::error_code ignored;
        acceptor_.close(ignored);
        release();
    }
    [[nodiscard]] bool finished() const noexcept {
        return active_ == 0;
    }

    std::deque<observed_connection> connections_;
    std::size_t held_{0};
    std::string redirect_location_;
    std::string_view redirect_source_ = "/redirect";
#if defined(RUVIA_ENABLE_HTTP2)
    std::deque<ruvia::http_response> http2_responses_;
    std::vector<std::pair<std::string, std::string>> http2_requests_;
#endif
    // Sent as Alt-Svc with every HTTP/1 200 response when not empty.
    std::string alt_svc_;
    std::vector<std::string> extra_alt_svc_headers_;
    std::optional<std::uint64_t> response_age_;

private:
    // asio owns the SSL app data; the observation uses its own slot.
    [[nodiscard]] static int observation_index() {
        static const int index = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
        return index;
    }
    static int select_alpn(SSL* ssl, const unsigned char** out, unsigned char* out_size, const unsigned char* in, unsigned int in_size, void*) {
        auto& observed = *static_cast<observed_connection*>(SSL_get_ex_data(ssl, observation_index()));
        observed.offered_alpn_.assign(reinterpret_cast<const char*>(in), in_size);
        static constexpr unsigned char preference[] = {2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
        unsigned char* selected = nullptr;
        if (SSL_select_next_proto(&selected, out_size, preference, sizeof(preference), in, in_size) != OPENSSL_NPN_NEGOTIATED) {
            return SSL_TLSEXT_ERR_ALERT_FATAL;
        }
        *out = selected;
        observed.selected_alpn_.assign(reinterpret_cast<const char*>(selected), *out_size);
        return SSL_TLSEXT_ERR_OK;
    }

    asio::awaitable<void> accept() {
        for (;;) {
            std::error_code error;
            auto socket = co_await acceptor_.async_accept(asio::redirect_error(asio::use_awaitable, error));
            if (error) {
                break;
            }
            auto& observed = connections_.emplace_back();
            ++active_;
            asio::co_spawn(acceptor_.get_executor(), serve(std::move(socket), observed), asio::detached);
        }
        --active_;
    }

    asio::awaitable<void> serve(asio::ip::tcp::socket socket, observed_connection& observed) {
        try {
            if (tls_ == nullptr) {
                co_await serve_http1(socket, observed);
            } else {
                asio::ssl::stream<asio::ip::tcp::socket&> stream(socket, *tls_);
                SSL_set_ex_data(stream.native_handle(), observation_index(), &observed);
                co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
                if (const char* name = SSL_get_servername(stream.native_handle(), TLSEXT_NAMETYPE_host_name)) {
                    observed.server_name_ = name;
                }
#if defined(RUVIA_ENABLE_HTTP2)
                if (observed.selected_alpn_ == "h2") {
                    co_await serve_http2(stream, observed);
                } else {
                    co_await serve_http1(stream, observed);
                }
#else
                co_await serve_http1(stream, observed);
#endif
            }
        } catch (const std::exception&) {
            // A client close or abort ends the connection; callers inspect closed_.
        }
        observed.closed_ = true;
        --active_;
    }

    template <typename stream_type>
    asio::awaitable<void> serve_http1(stream_type& stream, observed_connection& observed) {
        std::string input;
        for (;;) {
            const auto head_bytes = co_await asio::async_read_until(stream, asio::dynamic_buffer(input), "\r\n\r\n", asio::use_awaitable);
            const std::string head = input.substr(0, head_bytes);
            input.erase(0, head_bytes);
            const auto host = head.find("\r\nHost: ");
            const auto host_end = head.find("\r\n", host + 2);
            observed.authorities_.push_back(host == std::string::npos ? std::string() : head.substr(host + 8, host_end - host - 8));
            const auto target = head.substr(head.find(' ') + 1, head.find(' ', head.find(' ') + 1) - head.find(' ') - 1);
            if (head.find("\r\nUpgrade: ") != std::string::npos) {
                constexpr std::string_view switched = "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: chat\r\n\r\n";
                co_await asio::async_write(stream, asio::buffer(switched), asio::use_awaitable);
                std::array<char, 256> bytes{};
                for (;;) {
                    const auto count = co_await stream.async_read_some(asio::buffer(bytes), asio::use_awaitable);
                    co_await asio::async_write(stream, asio::buffer(bytes.data(), count), asio::use_awaitable);
                }
            }
            if (target == "/hold") {
                ++held_;
                std::error_code ignored;
                co_await gate_.async_wait(asio::redirect_error(asio::use_awaitable, ignored));
            }
            if (target == "/drain") {
                // Chunked content up to its last chunk, read before answering.
                const auto end = co_await asio::async_read_until(stream, asio::dynamic_buffer(input), "\r\n0\r\n\r\n", asio::use_awaitable);
                observed.content_bytes_ += end;
                input.erase(0, end);
            }
            if (target == redirect_source_ || target == "/drain-redirect") {
                if (target == "/drain-redirect") {
                    const auto end = co_await asio::async_read_until(stream, asio::dynamic_buffer(input), "\r\n0\r\n\r\n", asio::use_awaitable);
                    observed.content_bytes_ += end;
                    input.erase(0, end);
                }
                const std::string response = "HTTP/1.1 302 Found\r\nLocation: " + redirect_location_ + "\r\nContent-Length: 0\r\n\r\n";
                co_await asio::async_write(stream, asio::buffer(response), asio::use_awaitable);
                continue;
            }
            std::string alt_svc_lines = alt_svc_.empty() ? std::string() : "Alt-Svc: " + alt_svc_ + "\r\n";
            for (const auto& extra : extra_alt_svc_headers_) {
                alt_svc_lines += "Alt-Svc: " + extra + "\r\n";
            }
            if (response_age_) {
                alt_svc_lines += "Age: " + std::to_string(*response_age_) + "\r\n";
            }
            const std::string response = "HTTP/1.1 200 OK\r\n" + alt_svc_lines + "Content-Length: " + std::to_string(target.size()) + "\r\n\r\n" + target;
            co_await asio::async_write(stream, asio::buffer(response), asio::use_awaitable);
        }
    }

#if defined(RUVIA_ENABLE_HTTP2)
    template <typename stream_type>
    asio::awaitable<void> serve_http2(stream_type& stream, observed_connection& observed) {
        auto connection = ruvia::http2_connection::server();
        std::string output;
        std::array<char, 16384> input{};
        for (;;) {
            ruvia::test::drain_output(connection, output);
            if (!output.empty()) {
                co_await asio::async_write(stream, asio::buffer(output), asio::use_awaitable);
                output.clear();
            }
            const auto count = co_await stream.async_read_some(asio::buffer(input), asio::use_awaitable);
            const std::string_view bytes(input.data(), count);
            for (;;) {
                const auto status = connection.feed(bytes);
                if (status == ruvia::http2_feed_status::protocol_failure) {
                    throw std::runtime_error("invalid HTTP/2 input");
                }
                while (auto event = connection.next_event()) {
                    if (const auto* closed = event->stream_closed(); closed != nullptr && closed->source() == ruvia::http_stream_close_source::peer) {
                        observed.resets_.push_back(closed->try_http2_error().value_or(ruvia::http2_error_code::internal_error));
                    }
                    auto* request = event->request_head();
                    if (request == nullptr) {
                        continue;
                    }
                    const auto built = request->build_request();
                    observed.authorities_.emplace_back(built.authority());
                    ruvia::http_response response;
                    http2_requests_.emplace_back(built.method(), built.target());
                    if (!http2_responses_.empty()) {
                        response = std::move(http2_responses_.front());
                        http2_responses_.pop_front();
                    }
                    const auto plan = ruvia::plan_buffered_http_response_write(built.known_method(), response);
                    const auto stream_id = request->stream_id();
                    const auto submitted = connection.submit_response_head(stream_id, response, plan);
                    if (!submitted ||
                        (plan.send_body() && connection.submit_data(stream_id, response.body(), ruvia::http_stream_end::end_stream, 65535).status_ != ruvia::http_data_submit_status::complete)) {
                        throw std::runtime_error("HTTP/2 response rejected");
                    }
                }
                if (status != ruvia::http2_feed_status::events_pending) {
                    break;
                }
            }
        }
    }
#endif

    asio::ip::tcp::acceptor acceptor_;
    asio::steady_timer gate_;
    asio::ssl::context* tls_;
    std::size_t active_{0};
};

// Runs `exercise` against a client of `config`, then retires the client and
// every peer connection before the loop stops.
template <typename exercise_type>
void run_clients(ruvia::event_loop_attachment& attachment, std::initializer_list<routing_peer*> peers, std::span<const ruvia::http_client_config> configs, const ruvia::http_client_worker_config& worker_config, exercise_type&& exercise) {
    std::exception_ptr failure;
    auto loop = attachment.loop();
    const auto& worker = loop.worker();
    const auto run = [&]() -> ruvia::task<void> {
        {
            ruvia::http_client client(loop, configs, worker_config);
            try {
                co_await exercise(client, worker);
            } catch (...) {
                failure = std::current_exception();
            }
            co_await client.shutdown();
        }
        for (auto* peer : peers) {
            peer->stop();
        }
        for (auto* peer : peers) {
            while (!peer->finished()) {
                (void)co_await ruvia::sleep_for(worker, 1ms);
            }
        }
        attachment.request_stop();
    };
    auto root = loop.submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

template <typename exercise_type>
void run_client(asio::io_context& io, ruvia::event_loop_attachment& attachment, std::initializer_list<routing_peer*> peers, const ruvia::http_client_config& config, exercise_type&& exercise) {
    (void)io;
    run_clients(attachment, peers, std::span<const ruvia::http_client_config>(&config, 1), {}, std::forward<exercise_type>(exercise));
}

[[nodiscard]] ruvia::http_client_request_options route(std::optional<std::string_view> authority, std::optional<std::string_view> server_name = std::nullopt) {
    ruvia::http_client_request_options options;
    if (authority) {
        options.authority_.emplace(*authority);
    }
    if (server_name) {
        options.server_name_.emplace(*server_name);
    }
    return options;
}

ruvia::task<std::uint64_t> get(ruvia::http_client& client, std::string_view target, ruvia::http_client_request_options options, bool expect_reused) {
    auto response = unwrap_client(co_await client.ref().get(target).configure(std::move(options)).send());
    EXPECT_TRUE(response.ok());
    EXPECT_EQ(response.connection_info().reused_, expect_reused);
    const auto body = unwrap_client(co_await response.bytes());
    EXPECT_EQ(body.text(), target);
    co_return response.connection_info().id_;
}

#if defined(RUVIA_ENABLE_HTTP3)
void check_alt_svc_candidate(std::string field, std::optional<std::string_view> expected_host, std::optional<std::uint64_t> response_age = std::nullopt, std::string_view replacement = {}, std::optional<std::size_t> max_entries = std::nullopt) {
    ruvia::test::tls_identity identity("origin.example");
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer peer(io, &identity.context_);
    // Use an unambiguous alternate port even when the test TCP port varies.
    const std::uint16_t alternate_port = peer.port() == 9443 ? 9444 : 9443;
    const auto port_position = field.find("+port+");
    ASSERT_NE(port_position, std::string::npos);
    const auto port_text = std::to_string(alternate_port);
    for (auto pos = port_position; pos != std::string::npos; pos = field.find("+port+", pos + port_text.size())) {
        field.replace(pos, 6, port_text);
    }
    peer.alt_svc_ = field;
    peer.response_age_ = response_age;

    std::vector<std::string> candidates;
    ruvia::http_client_config config{.base_url_ = "https://origin.example", .dial_host_ = "127.0.0.1", .dial_port_ = peer.port()};
    config.versions_ = ruvia::http_client_versions{.http2_ = false, .http3_ = true};
    if (max_entries) {
        config.http3_.max_alt_svc_entries_ = *max_entries;
    }
    config.tls_.ca_file_ = identity.ca_file_;
    config.address_validator_ = std::make_shared<const ruvia::http_client_address_validator>([&](const ruvia::ip_address& address, ruvia::port_number port) {
        if (port == alternate_port) {
            candidates.push_back(address.to_string());
            return false;
        }
        return true;
    });
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto learned = unwrap_client(co_await client.ref().get("/learn").send());
        EXPECT_TRUE(learned.ok());
        EXPECT_EQ(learned.protocol_version(), ruvia::http_protocol_version::http11);
        (void)unwrap_client(co_await learned.bytes());
        if (!replacement.empty()) {
            peer.alt_svc_ = replacement;
            // Receive the update without first attempting the alternative.
            auto updated = unwrap_client(co_await client.ref().get("/update").configure({.versions_ = ruvia::http_client_versions{.http2_ = false, .http3_ = false}}).send());
            EXPECT_TRUE(updated.ok());
            (void)unwrap_client(co_await updated.bytes());
        }
        peer.alt_svc_.clear();
        auto follow_up = unwrap_client(co_await client.ref().get("/follow-up").send());
        EXPECT_TRUE(follow_up.ok());
        EXPECT_EQ(follow_up.protocol_version(), ruvia::http_protocol_version::http11);
        (void)unwrap_client(co_await follow_up.bytes());
    });
    if (expected_host) {
        EXPECT_EQ(candidates, std::vector<std::string>{std::string(*expected_host)}) << field;
    } else {
        EXPECT_TRUE(candidates.empty()) << field << ": " << ::testing::PrintToString(candidates);
    }
}
#endif

}  // namespace origin_routing_tests

TEST(Ruvia, http_client_request_routes_send_their_host_and_sni_and_share_connections_by_server_name) {
    using namespace origin_routing_tests;
    ruvia::test::tls_identity identity("a.example", "DNS:a.example,DNS:b.example,DNS:c.example");
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer peer(io, &identity.context_);
    ruvia::http_client_config config{.base_url_ = "https://alias.example", .dial_host_ = "127.0.0.1", .dial_port_ = peer.port()};
    config.versions_ = ruvia::http_client_versions{.http2_ = false};
    config.request_timeout_ = 5s;
    config.tls_.ca_file_ = identity.ca_file_;
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        EXPECT_EQ(client.ref().stats().open_connections_, 0U);
        const auto a = co_await get(client, "/a1", route("a.example"), false);
        // HTTP/1 keep-alive reuse follows (dial, server name); Host is not part of the key.
        const auto a_again = co_await get(client, "/a2", route("a.example"), true);
        EXPECT_EQ(a_again, a);
        const auto b = co_await get(client, "/b1", route("b.example:8443"), false);
        EXPECT_NE(b, a);
        const auto c = co_await get(client, "/c1", route("c.example", "a.example"), true);
        EXPECT_EQ(c, a);
        EXPECT_EQ(client.ref().stats().open_connections_, 2U);
        EXPECT_THROW((void)client.ref().get("/").configure(route("user@a.example")), std::invalid_argument);
        EXPECT_THROW((void)client.ref().get("/").configure(route("a.example:0")), std::invalid_argument);
        EXPECT_THROW((void)client.ref().get("/").configure(route(std::nullopt, "bad host")), std::invalid_argument);
    });
    ASSERT_EQ(peer.connections_.size(), 2U);
    const auto& first = peer.connections_[0];
    EXPECT_EQ(first.server_name_, "a.example");
    EXPECT_EQ(first.authorities_, (std::deque<std::string>{"a.example", "a.example", "c.example"}));
    const auto& second = peer.connections_[1];
    EXPECT_EQ(second.server_name_, "b.example");
    EXPECT_EQ(second.authorities_, (std::deque<std::string>{"b.example:8443"}));
}

TEST(Ruvia, http_client_request_dial_overrides_reach_another_listener) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer alias_peer(io, nullptr);
    routing_peer other_peer(io, nullptr);
    const std::string base_url = "http://127.0.0.1:" + std::to_string(alias_peer.port());
    ruvia::http_client_config config{.base_url_ = base_url};
    config.request_timeout_ = 5s;
    run_client(io, attachment, {&alias_peer, &other_peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        (void)co_await get(client, "/alias", {}, false);
        ruvia::http_client_request_options options = route("visitor.example:8080");
        options.dial_host_.emplace("127.0.0.1");
        options.dial_port_ = other_peer.port();
        (void)co_await get(client, "/other", std::move(options), false);
        // The alias connection is not the overridden route's.
        options = route("visitor.example:8080");
        options.dial_host_.emplace("127.0.0.1");
        options.dial_port_ = alias_peer.port();
        (void)co_await get(client, "/back", std::move(options), true);
    });
    ASSERT_EQ(other_peer.connections_.size(), 1U);
    EXPECT_EQ(other_peer.connections_[0].authorities_, (std::deque<std::string>{"visitor.example:8080"}));
    ASSERT_EQ(alias_peer.connections_.size(), 1U);
    EXPECT_EQ(alias_peer.connections_[0].authorities_.size(), 2U);
    EXPECT_EQ(alias_peer.connections_[0].authorities_.back(), "visitor.example:8080");
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, http_client_upgrade_on_a_negotiated_h2_origin_uses_an_http11_connection) {
    using namespace origin_routing_tests;
    ruvia::test::tls_identity identity("origin.example");
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer peer(io, &identity.context_);
    ruvia::http_client_config config{.base_url_ = "https://origin.example", .dial_host_ = "127.0.0.1", .dial_port_ = peer.port()};
    config.request_timeout_ = 5s;
    config.tls_.ca_file_ = identity.ca_file_;
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto ordinary = unwrap_client(co_await client.ref().get("/ordinary").send());
        EXPECT_TRUE(ordinary.protocol_version() == ruvia::http_protocol_version::http2);
        (void)unwrap_client(co_await ordinary.bytes());
        auto upgraded = unwrap_client(co_await client.ref().get("/chat").set_header("Connection", "Upgrade").set_header("Upgrade", "chat").upgrade());
        auto* tunnel = upgraded.tunnel();
        if (tunnel == nullptr) {
            ADD_FAILURE() << "Upgrade was not switched";
            co_return;
        }
        EXPECT_EQ(tunnel->status().value(), 101);
        EXPECT_TRUE(tunnel->protocol_version() == ruvia::http_protocol_version::http11);
        tunnel->stream().abort();
        // Ordinary requests keep multiplexing on the h2 connection.
        auto again = unwrap_client(co_await client.ref().get("/again").send());
        EXPECT_TRUE(again.protocol_version() == ruvia::http_protocol_version::http2);
        EXPECT_TRUE(again.connection_info().reused_);
        (void)unwrap_client(co_await again.bytes());
    });
    ASSERT_EQ(peer.connections_.size(), 2U);
    EXPECT_EQ(peer.connections_[0].selected_alpn_, "h2");
    EXPECT_EQ(peer.connections_[0].authorities_, (std::deque<std::string>{"origin.example", "origin.example"}));
    EXPECT_EQ(peer.connections_[1].offered_alpn_, std::string_view("\x08http/1.1"));
    EXPECT_EQ(peer.connections_[1].selected_alpn_, "http/1.1");
}
#endif

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, http_client_request_versions_override_the_alias_offer) {
    using namespace origin_routing_tests;
    ruvia::test::tls_identity identity("origin.example");
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer peer(io, &identity.context_);
    ruvia::http_client_config config{.base_url_ = "https://origin.example", .dial_host_ = "127.0.0.1", .dial_port_ = peer.port()};
    config.request_timeout_ = 5s;
    config.tls_.ca_file_ = identity.ca_file_;
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto multiplexed = unwrap_client(co_await client.ref().get("/h2").send());
        EXPECT_TRUE(multiplexed.protocol_version() == ruvia::http_protocol_version::http2);
        (void)unwrap_client(co_await multiplexed.bytes());
        ruvia::http_client_request_options http1;
        http1.versions_ = ruvia::http_client_versions{.http2_ = false};
        auto serial = unwrap_client(co_await client.ref().get("/h1").configure(std::move(http1)).send());
        EXPECT_TRUE(serial.protocol_version() == ruvia::http_protocol_version::http11);
        const auto body = unwrap_client(co_await serial.bytes());
        EXPECT_EQ(body.text(), "/h1");
        ruvia::http_client_request_options none;
        none.versions_ = ruvia::http_client_versions{.http1_ = false, .http2_ = false};
        EXPECT_THROW((void)client.ref().get("/").configure(std::move(none)), std::invalid_argument);
    });
    ASSERT_EQ(peer.connections_.size(), 2U);
    EXPECT_EQ(peer.connections_[0].selected_alpn_, "h2");
    EXPECT_EQ(peer.connections_[1].offered_alpn_, std::string_view("\x08http/1.1"));
}

TEST(Ruvia, http_client_http2_head_redirects_keep_query_and_empty_fragment) {
    using namespace origin_routing_tests;
    ruvia::test::tls_identity identity("origin.example");
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer peer(io, &identity.context_);
    const auto base_url = "https://origin.example:" + std::to_string(peer.port());
    ruvia::http_client_config config{.base_url_ = base_url, .dial_host_ = "127.0.0.1"};
    config.versions_ = ruvia::http_client_versions{.http1_ = false};
    config.request_timeout_ = 5s;
    config.tls_.ca_file_ = identity.ca_file_;

    struct redirect_step final {
        std::string_view target_;
        std::string_view fragment_;
        ruvia::http_status_code status_;
        std::string_view location_;
    };
    constexpr redirect_step steps[]{
        {"/redirect/start?old=1", "", ruvia::http_status::see_other, "next?value=a%2Fb?c&empty=#section"},
        {"/redirect/next?value=a%2Fb?c&empty=", "#section", ruvia::http_status::temporary_redirect, "#"},
        {"/redirect/next?value=a%2Fb?c&empty=", "#", ruvia::http_status::temporary_redirect, "?value=landed%2Fok&empty="},
        {"/redirect/next?value=landed%2Fok&empty=", "#", ruvia::http_status::ok, ""},
    };
    for (const auto& step : steps) {
        auto& response = peer.http2_responses_.emplace_back();
        response.status(step.status_);
        if (step.location_.empty()) {
            response.body("landed");
        } else {
            response.header("location", step.location_);
        }
    }

    std::size_t hops = 0;
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto request = client.ref().head(steps[0].target_);
        request.on_redirect([&](const ruvia::http_client_redirect_hop& hop) {
            const auto from = hops++;
            const auto to = from + 1;
            EXPECT_LT(to, std::size(steps));
            if (to >= std::size(steps)) {
                return false;
            }
            SCOPED_TRACE(from);
            EXPECT_FALSE(hop.cross_origin());
            EXPECT_EQ(hop.status(), steps[from].status_);
            EXPECT_EQ(hop.source_target(), steps[from].target_);
            EXPECT_EQ(hop.target(), steps[to].target_);
            EXPECT_EQ(hop.source_url(), base_url + std::string(steps[from].target_) + std::string(steps[from].fragment_));
            EXPECT_EQ(hop.target_url(), base_url + std::string(steps[to].target_) + std::string(steps[to].fragment_));
            return true;
        });
        auto response = unwrap_client(co_await std::move(request).send());
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(response.protocol_version(), ruvia::http_protocol_version::http2);
        EXPECT_EQ(response.header("content-length"), "6");
        EXPECT_TRUE(unwrap_client(co_await response.bytes()).empty());
    });

    EXPECT_EQ(hops, std::size(steps) - 1);
    ASSERT_EQ(peer.http2_requests_.size(), std::size(steps));
    for (std::size_t index = 0; index < std::size(steps); ++index) {
        SCOPED_TRACE(index);
        EXPECT_EQ(peer.http2_requests_[index].first, "HEAD");
        EXPECT_EQ(peer.http2_requests_[index].second, steps[index].target_);
    }
}

TEST(Ruvia, http_client_cross_origin_redirect_inherits_destination_versions) {
    using namespace origin_routing_tests;
    ruvia::test::tls_identity identity("destination.example");
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer source(io, nullptr);
    routing_peer destination(io, &identity.context_);
    const auto source_url = "http://127.0.0.1:" + std::to_string(source.port());
    source.redirect_location_ = "https://destination.example/landing";
    const std::array configs{
        ruvia::http_client_config{.base_url_ = source_url},
        ruvia::http_client_config{.alias_ = "destination", .base_url_ = "https://destination.example/", .dial_host_ = "127.0.0.1", .dial_port_ = destination.port(), .tls_ = {.ca_file_ = identity.ca_file_}},
    };
    run_clients(attachment, {&source, &destination}, configs, {}, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        ruvia::http_client_request_options options;
        options.versions_ = ruvia::http_client_versions{.http2_ = false};
        auto response = unwrap_client(co_await client.ref().get("/redirect").configure(std::move(options)).send());
        EXPECT_TRUE(response.ok());
        EXPECT_EQ(response.protocol_version(), ruvia::http_protocol_version::http2);
        (void)unwrap_client(co_await response.bytes());
    });
    ASSERT_EQ(destination.connections_.size(), 1U);
    EXPECT_EQ(destination.connections_.front().selected_alpn_, "h2");
}
#endif

#if defined(RUVIA_ENABLE_HTTP3)
TEST(Ruvia, http_client_unreachable_alt_svc_falls_back_to_tcp_and_rests) {
    using namespace origin_routing_tests;
    ruvia::test::tls_identity identity("origin.example");
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer peer(io, &identity.context_);
    // A UDP endpoint that never answers a QUIC Initial.
    asio::ip::udp::socket sink(io, {asio::ip::make_address("127.0.0.1"), 0});
    std::size_t datagrams = 0;
    bool sink_done = false;
    asio::co_spawn(io, [&]() -> asio::awaitable<void> {
        std::array<char, 2048> bytes{};
        asio::ip::udp::endpoint sender;
        for (;;) {
            std::error_code error;
            (void)co_await sink.async_receive_from(asio::buffer(bytes), sender, asio::redirect_error(asio::use_awaitable, error));
            if (error) {
                break;
            }
            ++datagrams;
        }
        sink_done = true;
    }, asio::detached);
    peer.alt_svc_ = "h3=\":" + std::to_string(sink.local_endpoint().port()) + "\"";
    ruvia::http_client_config config{.base_url_ = "https://origin.example", .dial_host_ = "127.0.0.1", .dial_port_ = peer.port()};
    config.versions_ = ruvia::http_client_versions{.http2_ = false, .http3_ = true};
    config.connect_timeout_ = 300ms;
    config.request_timeout_ = 5s;
    config.tls_.ca_file_ = identity.ca_file_;
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        auto learned = unwrap_client(co_await client.ref().get("/learn").send());
        EXPECT_TRUE(learned.protocol_version() == ruvia::http_protocol_version::http11);
        (void)unwrap_client(co_await learned.bytes());
        // The advertised alternative never answers: the request falls back to TCP.
        auto fallback = unwrap_client(co_await client.ref().get("/fallback").send());
        EXPECT_TRUE(fallback.protocol_version() == ruvia::http_protocol_version::http11);
        const auto fallback_body = unwrap_client(co_await fallback.bytes());
        EXPECT_EQ(fallback_body.text(), "/fallback");
        (void)co_await ruvia::sleep_for(worker, 100ms);
        EXPECT_NE(datagrams, 0U);
        const auto attempted = datagrams;
        // The failed alternative rests even though every response re-advertises it.
        for (int request = 0; request != 3; ++request) {
            auto rested = unwrap_client(co_await client.ref().get("/rested").send());
            EXPECT_TRUE(rested.protocol_version() == ruvia::http_protocol_version::http11);
            (void)unwrap_client(co_await rested.bytes());
        }
        (void)co_await ruvia::sleep_for(worker, 100ms);
        EXPECT_EQ(datagrams, attempted);
        std::error_code ignored;
        sink.close(ignored);
        while (!sink_done) {
            (void)co_await ruvia::sleep_for(worker, 1ms);
        }
    });
}

TEST(Ruvia, http_client_origin_less_alias_follows_alt_svc_per_route) {
    using namespace origin_routing_tests;
    ruvia::test::tls_identity identity("origin.example");
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer peer(io, &identity.context_);
    asio::ip::udp::socket sink(io, {asio::ip::make_address("127.0.0.1"), 0});
    std::size_t datagrams = 0;
    bool sink_done = false;
    asio::co_spawn(io, [&]() -> asio::awaitable<void> {
        std::array<char, 2048> bytes{};
        asio::ip::udp::endpoint sender;
        for (;;) {
            std::error_code error;
            (void)co_await sink.async_receive_from(asio::buffer(bytes), sender, asio::redirect_error(asio::use_awaitable, error));
            if (error) {
                break;
            }
            ++datagrams;
        }
        sink_done = true;
    }, asio::detached);
    const auto alternative_port = sink.local_endpoint().port();
    peer.alt_svc_ = "h3=\":" + std::to_string(alternative_port) + "\"";
    std::vector<std::uint16_t> validated_ports;
    ruvia::http_client_config config{.base_url_ = "https://"};
    config.address_validator_ = std::make_shared<const ruvia::http_client_address_validator>([&validated_ports](const ruvia::ip_address&, ruvia::port_number port) {
        validated_ports.push_back(port.value());
        return true;
    });
    config.versions_ = ruvia::http_client_versions{.http2_ = false, .http3_ = true};
    config.connect_timeout_ = 300ms;
    config.request_timeout_ = 5s;
    config.tls_.ca_file_ = identity.ca_file_;
    const auto route = [&peer] {
        ruvia::http_client_request_options options;
        options.authority_ = std::string("origin.example");
        options.dial_host_ = std::string("127.0.0.1");
        options.dial_port_ = ruvia::port_number(peer.port());
        return options;
    };
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        auto learned = unwrap_client(co_await client.ref().get("/learn").configure(route()).send());
        EXPECT_TRUE(learned.protocol_version() == ruvia::http_protocol_version::http11);
        (void)unwrap_client(co_await learned.bytes());
        // The route's advertised alternative is tried, then TCP serves the request.
        auto fallback = unwrap_client(co_await client.ref().get("/fallback").configure(route()).send());
        EXPECT_TRUE(fallback.protocol_version() == ruvia::http_protocol_version::http11);
        const auto body = unwrap_client(co_await fallback.bytes());
        EXPECT_EQ(body.text(), "/fallback");
        (void)co_await ruvia::sleep_for(worker, 100ms);
        EXPECT_NE(datagrams, 0U);
        std::error_code ignored;
        sink.close(ignored);
        while (!sink_done) {
            (void)co_await ruvia::sleep_for(worker, 1ms);
        }
    });
    // The advertised endpoint passed the alias's address validator before dialing.
    EXPECT_NE(std::ranges::find(validated_ports, alternative_port), validated_ports.end());
}

TEST(Ruvia, http_client_alt_svc_accepts_quoted_authorities_and_parameters) {
    using origin_routing_tests::check_alt_svc_candidate;
    check_alt_svc_candidate(R"(w%3Dx%3Ay#z="alt.example:443", x%25y=":443", h3="127.0.0.2:+port+"; ext="a,b;c")", "127.0.0.2");
    check_alt_svc_candidate(R"(h3="[::1]:+port+")", "::1");
    check_alt_svc_candidate(R"(h3="\:+port+"; ma=3600; persist=1)", "127.0.0.1");
    check_alt_svc_candidate(R"(h3=":+port+"; ma="3\600"; persist=2)", "127.0.0.1");
}

TEST(Ruvia, http_client_alt_svc_cache_limit_keeps_the_preferred_alternative) {
    origin_routing_tests::check_alt_svc_candidate(R"(h3=":+port+", h3="127.0.0.2:+port+")", "127.0.0.1", std::nullopt, {}, 1);
}

TEST(Ruvia, http_client_alt_svc_max_age_counts_response_age) {
    using origin_routing_tests::check_alt_svc_candidate;
    check_alt_svc_candidate(R"(h3=":+port+"; ma=3600)", "127.0.0.1", 120);
    check_alt_svc_candidate(R"(h3=":+port+"; ma=60)", std::nullopt, 120);
    check_alt_svc_candidate(R"(h3=":+port+"; ma=0)", std::nullopt);
    check_alt_svc_candidate(R"(h3=":+port+")", "127.0.0.1", 23 * 3600);
    check_alt_svc_candidate(R"(h3=":+port+")", std::nullopt, 25 * 3600);
    check_alt_svc_candidate(R"(h3=":+port+"; persist=1)", std::nullopt, std::nullopt, R"(h3=":443"; ma=0)");
}

TEST(Ruvia, http_client_alt_svc_clear_removes_persisted_alternative) {
    origin_routing_tests::check_alt_svc_candidate(R"(h3=":+port+"; ma=3600; persist=1)", std::nullopt, std::nullopt, "clear");
}

TEST(Ruvia, http_client_second_alt_svc_clear_header_evicts_advertised_service) {
    using namespace origin_routing_tests;
    ruvia::test::tls_identity identity("origin.example");
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer peer(io, &identity.context_);
    asio::ip::udp::socket sink(io, {asio::ip::make_address("127.0.0.1"), 0});
    std::size_t datagrams = 0;
    bool sink_done = false;
    asio::co_spawn(io, [&]() -> asio::awaitable<void> {
        std::array<char, 2048> bytes{};
        asio::ip::udp::endpoint sender;
        for (;;) {
            std::error_code error;
            (void)co_await sink.async_receive_from(asio::buffer(bytes), sender, asio::redirect_error(asio::use_awaitable, error));
            if (error) {
                break;
            }
            ++datagrams;
        }
        sink_done = true;
    }, asio::detached);

    const auto alternative_port = sink.local_endpoint().port();
    // First advertise h3, then clear it in a second Alt-Svc header field on the same response (RFC 7838 §3).
    peer.alt_svc_ = "h3=\":" + std::to_string(alternative_port) + "\"";
    peer.extra_alt_svc_headers_ = {"clear"};

    ruvia::http_client_config config{.base_url_ = "https://origin.example", .dial_host_ = "127.0.0.1", .dial_port_ = peer.port()};
    config.versions_ = ruvia::http_client_versions{.http2_ = false, .http3_ = true};
    config.connect_timeout_ = 300ms;
    config.request_timeout_ = 5s;
    config.tls_.ca_file_ = identity.ca_file_;
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        auto initial = unwrap_client(co_await client.ref().get("/cleared-in-same-response").send());
        EXPECT_EQ(initial.protocol_version(), ruvia::http_protocol_version::http11);
        (void)unwrap_client(co_await initial.bytes());

        // Subsequent request must stay on TCP without dialing the cleared UDP alternative.
        peer.alt_svc_.clear();
        peer.extra_alt_svc_headers_.clear();
        auto follow_up = unwrap_client(co_await client.ref().get("/after-clear").send());
        EXPECT_EQ(follow_up.protocol_version(), ruvia::http_protocol_version::http11);
        const auto follow_up_body = unwrap_client(co_await follow_up.bytes());
        EXPECT_EQ(follow_up_body.text(), "/after-clear");
        (void)co_await ruvia::sleep_for(worker, 50ms);
        EXPECT_EQ(datagrams, 0U);

        // Sanity check: advertising without trailing clear does attempt HTTP/3, and a subsequent
        // response carrying h3 followed by Alt-Svc: clear evicts the previously cached entry too.
        peer.alt_svc_ = "h3=\":" + std::to_string(alternative_port) + "\"; ma=3600";
        auto advertised = unwrap_client(co_await client.ref().get("/advertise").send());
        (void)unwrap_client(co_await advertised.bytes());
        peer.extra_alt_svc_headers_ = {"clear"};
        // Force a TCP response that carries both h3 and trailing clear before HTTP/3 is attempted:
        auto evicted = unwrap_client(co_await client.ref().get("/evict").configure({.versions_ = ruvia::http_client_versions{.http2_ = false, .http3_ = false}}).send());
        (void)unwrap_client(co_await evicted.bytes());
        peer.alt_svc_.clear();
        peer.extra_alt_svc_headers_.clear();

        auto after_evict = unwrap_client(co_await client.ref().get("/after-evict").send());
        EXPECT_EQ(after_evict.protocol_version(), ruvia::http_protocol_version::http11);
        (void)unwrap_client(co_await after_evict.bytes());
        (void)co_await ruvia::sleep_for(worker, 50ms);
        EXPECT_EQ(datagrams, 0U);

        std::error_code ignored;
        sink.close(ignored);
        while (!sink_done) {
            (void)co_await ruvia::sleep_for(worker, 1ms);
        }
    });
}
#endif

TEST(Ruvia, http_client_connection_limits_bound_open_and_idle_connections_without_preallocation) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer peer(io, nullptr);
    const std::string base_url = "http://127.0.0.1:" + std::to_string(peer.port());
    ruvia::http_client_config config{.base_url_ = base_url};
    config.request_timeout_ = 5s;
    config.connection_limits_ = {.max_open_ = 2, .max_idle_http1_ = 1, .max_idle_multiplexed_ = 0};
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        auto origin_ref = client.ref();
        EXPECT_EQ(origin_ref.stats().open_connections_, 0U);
        std::optional<std::uint64_t> first_id;
        std::optional<std::uint64_t> second_id;
        ruvia::task_scope held(worker);
        const auto hold = [&](std::optional<std::uint64_t>& id) -> ruvia::task<void> {
            auto response = unwrap_client(co_await origin_ref.get("/hold").send());
            id = response.connection_info().id_;
            (void)unwrap_client(co_await response.bytes());
        };
        held.spawn(hold(first_id));
        held.spawn(hold(second_id));
        while (peer.held_ != 2) {
            (void)co_await ruvia::sleep_for(worker, 1ms);
        }
        EXPECT_EQ(origin_ref.stats().open_connections_, 2U);
        // max_open_ is reached by two active connections: a third request
        // waits for admission until its acquisition bound.
        auto waiting = origin_ref.get("/late");
        waiting.configure({.timeouts_ = {.acquire_ = 50ms}});
        try {
            (void)unwrap_client(co_await std::move(waiting).send());
            ADD_FAILURE() << "admission beyond max_open_ succeeded";
        } catch (const ruvia::http_client_error& client_error) {
            EXPECT_EQ(client_error.code(), std::errc::timed_out);
            EXPECT_FALSE(client_error.request_written());
        } catch (const std::system_error& error) {
            ADD_FAILURE() << "expected http_client_error, got system_error: " << error.what();
        }
        peer.release();
        co_await held.join();
        // Beyond max_idle_http1_ the least recently used idle connection closed.
        for (int attempt = 0; attempt != 1000 && origin_ref.stats().open_connections_ != 1; ++attempt) {
            (void)co_await ruvia::sleep_for(worker, 1ms);
        }
        EXPECT_EQ(origin_ref.stats().open_connections_, 1U);
        EXPECT_EQ(origin_ref.stats().idle_connections_, 1U);
        auto reused = unwrap_client(co_await origin_ref.get("/reuse").send());
        EXPECT_TRUE(reused.connection_info().reused_);
        const auto kept = reused.connection_info().id_;
        EXPECT_TRUE(kept == *first_id || kept == *second_id);
        (void)unwrap_client(co_await reused.bytes());
        EXPECT_TRUE(origin_ref.close_connection(kept));
        for (int attempt = 0; attempt != 1000 && origin_ref.stats().open_connections_ != 0; ++attempt) {
            (void)co_await ruvia::sleep_for(worker, 1ms);
        }
        EXPECT_EQ(origin_ref.stats().open_connections_, 0U);
        EXPECT_EQ(origin_ref.stats().idle_connections_, 0U);
    });
    ASSERT_EQ(peer.connections_.size(), 2U);
    EXPECT_TRUE(peer.connections_[0].closed_);
    EXPECT_TRUE(peer.connections_[1].closed_);
}

TEST(Ruvia, http_client_reuses_the_most_recently_idle_http1_connection) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer peer(io, nullptr);
    const std::string base_url = "http://127.0.0.1:" + std::to_string(peer.port());
    ruvia::http_client_config config{.base_url_ = base_url};
    config.request_timeout_ = 5s;
    config.idle_timeout_.reset();
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        auto origin_ref = client.ref();
        ruvia::task_scope held(worker);
        const auto hold = [&]() -> ruvia::task<void> {
            auto response = unwrap_client(co_await origin_ref.get("/hold").send());
            (void)unwrap_client(co_await response.bytes());
        };
        held.spawn(hold());
        held.spawn(hold());
        while (peer.held_ != 2) {
            (void)co_await ruvia::sleep_for(worker, 1ms);
        }
        peer.release();
        co_await held.join();
        for (int attempt = 0; attempt != 1000 && origin_ref.stats().idle_connections_ != 2; ++attempt) {
            (void)co_await ruvia::sleep_for(worker, 1ms);
        }
        EXPECT_EQ(origin_ref.stats().idle_connections_, 2U);
        // Keep the older idle connection live while the newer one repeatedly
        // leaves and re-enters the idle set without an intervening timeout.
        const auto first = co_await get(client, "/one", {}, true);
        for (unsigned reuse = 0; reuse != 96; ++reuse) {
            EXPECT_EQ(co_await get(client, "/again", {}, true), first);
        }
        EXPECT_EQ(origin_ref.stats().open_connections_, 2U);
    });
    EXPECT_EQ(peer.connections_.size(), 2U);
}

TEST(Ruvia, http_client_upload_progress_keeps_the_response_head_wait_alive) {
    using namespace origin_routing_tests;
    constexpr std::size_t chunk_count = 12;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer peer(io, nullptr);
    const std::string base_url = "http://127.0.0.1:" + std::to_string(peer.port());
    ruvia::http_client_config config{.base_url_ = base_url};
    config.read_timeout_ = 500ms;
    config.request_timeout_ = 5s;
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        // The origin reads the complete request before it answers; the upload
        // outlasts read_timeout_ while every chunk arrives within it.
        auto exchange = unwrap_client(co_await client.ref().post("/drain").upload());
        for (std::size_t chunk = 0; chunk != chunk_count; ++chunk) {
            check_client(co_await exchange.body().write(std::string_view("chunk")));
            (void)co_await ruvia::sleep_for(worker, 50ms);
        }
        check_client(co_await exchange.body().finish());
        auto response = unwrap_client(co_await exchange.response());
        EXPECT_TRUE(response.ok());
        const auto body = unwrap_client(co_await response.bytes());
        EXPECT_EQ(body.text(), "/drain");
    });
    ASSERT_EQ(peer.connections_.size(), 1U);
    EXPECT_GT(peer.connections_[0].content_bytes_, chunk_count * 5U);
}

TEST(Ruvia, http_client_upgrade_tunnels_follow_their_own_idle_timeout) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer peer(io, nullptr);
    const std::string base_url = "http://127.0.0.1:" + std::to_string(peer.port());
    ruvia::http_client_config config{.base_url_ = base_url};
    config.read_timeout_ = 50ms;
    config.request_timeout_ = 5s;
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        const auto upgrade = [&](ruvia::http_client_tunnel_config tunnel) {
            return client.ref().get("/chat").set_header("Connection", "Upgrade").set_header("Upgrade", "chat").upgrade(tunnel);
        };
        {
            // Without an idle timeout, read_timeout_ no longer bounds the tunnel.
            auto opened = unwrap_client(co_await upgrade({}));
            auto* tunnel = opened.tunnel();
            if (tunnel == nullptr) {
                ADD_FAILURE() << "Upgrade was not switched";
                co_return;
            }
            (void)co_await ruvia::sleep_for(worker, 200ms);
            co_await tunnel->stream().write(std::string_view("ping"));
            const auto echoed = co_await tunnel->stream().read_text();
            EXPECT_TRUE(echoed == std::optional<std::string_view>("ping"));
        }
        {
            auto opened = unwrap_client(co_await upgrade({.idle_timeout_ = std::chrono::milliseconds(150)}));
            auto* tunnel = opened.tunnel();
            if (tunnel == nullptr) {
                ADD_FAILURE() << "Upgrade was not switched";
                co_return;
            }
            // Traffic in either direction restarts the idle bound.
            for (int round = 0; round != 3; ++round) {
                (void)co_await ruvia::sleep_for(worker, 75ms);
                co_await tunnel->stream().write(std::string_view("tick"));
                EXPECT_TRUE((co_await tunnel->stream().read_text()) == std::optional<std::string_view>("tick"));
            }
            std::optional<std::error_code> failure;
            try {
                (void)co_await tunnel->stream().read();
            } catch (const ruvia::http_client_error& error) {
                failure = error.code();
            }
            EXPECT_EQ(failure, std::make_error_code(std::errc::timed_out));
        }
    });
}

TEST(Ruvia, http1_client_abandoned_upload_keeps_the_early_response) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer peer(io, nullptr);
    const std::string base_url = "http://127.0.0.1:" + std::to_string(peer.port());
    ruvia::http_client_config config{.base_url_ = base_url};
    config.request_timeout_ = 5s;
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto exchange = unwrap_client(co_await client.ref().post("/early").upload());
        EXPECT_TRUE(exchange.body().writable());
        check_client(co_await exchange.body().write(std::string_view("partial")));
        auto response = unwrap_client(co_await exchange.response());
        EXPECT_TRUE(response.ok());
        exchange.body().abandon();
        EXPECT_FALSE(exchange.body().complete());
        EXPECT_FALSE(exchange.body().writable());
        const auto late_write = co_await exchange.body().write(std::string_view("late"));
        EXPECT_FALSE(late_write.has_value());
        const auto body = unwrap_client(co_await response.bytes());
        EXPECT_EQ(body.text(), "/early");
        // The unfinished request leaves the connection unusable.
        auto next = unwrap_client(co_await client.ref().get("/next").send());
        EXPECT_FALSE(next.connection_info().reused_);
        (void)unwrap_client(co_await next.bytes());
    });
    ASSERT_EQ(peer.connections_.size(), 2U);
    EXPECT_TRUE(peer.connections_[0].closed_);
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, http2_client_abandoned_upload_ends_only_its_sending_half) {
    using namespace origin_routing_tests;
    ruvia::test::tls_identity identity("origin.example");
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer peer(io, &identity.context_);
    ruvia::http_client_config config{.base_url_ = "https://origin.example", .dial_host_ = "127.0.0.1", .dial_port_ = peer.port()};
    config.request_timeout_ = 5s;
    config.tls_.ca_file_ = identity.ca_file_;
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        // The origin answers the head at once and completes its response
        // while the request content is still open.
        auto exchange = unwrap_client(co_await client.ref().post("/early").upload());
        auto response = unwrap_client(co_await exchange.response());
        EXPECT_TRUE(response.ok());
        EXPECT_TRUE(response.protocol_version() == ruvia::http_protocol_version::http2);
        exchange.body().abandon();
        EXPECT_FALSE(exchange.body().complete());
        const auto body = unwrap_client(co_await response.bytes());
        EXPECT_TRUE(body.empty());
        EXPECT_TRUE(unwrap_client(response.body().verify_complete()));
        for (int attempt = 0; attempt != 200 && (peer.connections_.empty() || peer.connections_[0].resets_.empty()); ++attempt) {
            (void)co_await ruvia::sleep_for(worker, 5ms);
        }
    });
    ASSERT_EQ(peer.connections_.size(), 1U);
    EXPECT_EQ(peer.connections_[0].resets_, (std::deque<ruvia::http2_error_code>{ruvia::http2_error_code::no_error}));
}
#endif

TEST(Ruvia, http_client_worker_idle_bound_spans_aliases) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer first_peer(io, nullptr);
    routing_peer second_peer(io, nullptr);
    const std::string first_url = "http://127.0.0.1:" + std::to_string(first_peer.port());
    const std::string second_url = "http://127.0.0.1:" + std::to_string(second_peer.port());
    const std::array configs{ruvia::http_client_config{.alias_ = "first", .base_url_ = first_url}, ruvia::http_client_config{.alias_ = "second", .base_url_ = second_url}};
    run_clients(attachment, {&first_peer, &second_peer}, configs, {.max_idle_http1_ = 1}, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        const auto first = client.ref("first");
        const auto second = client.ref("second");
        auto a = unwrap_client(co_await first.get("/a").send());
        (void)unwrap_client(co_await a.bytes());
        EXPECT_EQ(first.stats().idle_connections_, 1U);
        auto b = unwrap_client(co_await second.get("/b").send());
        (void)unwrap_client(co_await b.bytes());
        // Each alias allows 64 idle connections; the worker keeps one, so
        // the least recently used, of the other alias, closes.
        for (int attempt = 0; attempt != 200 && first.stats().open_connections_ != 0; ++attempt) {
            (void)co_await ruvia::sleep_for(worker, 5ms);
        }
        EXPECT_EQ(first.stats().open_connections_, 0U);
        EXPECT_EQ(second.stats().idle_connections_, 1U);
    });
    ASSERT_EQ(first_peer.connections_.size(), 1U);
    EXPECT_TRUE(first_peer.connections_[0].closed_);
}

TEST(Ruvia, http_client_redirect_ranks_equivalent_ipv6_origins_by_tls_then_registration) {
    using namespace origin_routing_tests;
    ruvia::test::tls_identity identity("source.example", "DNS:source.example,DNS:fallback.example");
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer source(io, &identity.context_);
    routing_peer destination(io, &identity.context_);
    source.redirect_location_ = "https://[2001:0db8:0:0:0:0:0:1]:443/landing";
    const auto config = [&identity](std::string_view alias, std::string_view url, const routing_peer& peer, std::string_view name) {
        return ruvia::http_client_config{.alias_ = alias, .base_url_ = url, .dial_host_ = "127.0.0.1", .dial_port_ = peer.port(), .versions_ = {.http2_ = false}, .tls_ = {.ca_file_ = identity.ca_file_, .server_name_ = std::string(name)}};
    };
    // The first TLS match is neither the first alias lexically nor the literal
    // spelling in Location. The earliest registration is a different profile.
    const std::array configs{
        config("default", "https://source.example", source, "source.example"),
        config("fallback", "https://[2001:0db8:0:0:0:0:0:1]", destination, "fallback.example"),
        config("z-first", "https://[2001:db8::1]", destination, "source.example"),
        config("a-second", "https://[2001:0db8:0:0:0:0:0:1]", destination, "source.example"),
    };
    run_clients(attachment, {&source, &destination}, configs, {}, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        for (const auto alias : {"a-second", "z-first", "fallback"}) {
            auto response = unwrap_client(co_await client.ref().get("/redirect").send());
            EXPECT_TRUE(response.ok());
            const auto body = unwrap_client(co_await response.bytes());
            EXPECT_EQ(body.text(), "/landing");
            EXPECT_TRUE(client.remove(alias));
        }
    });
    ASSERT_EQ(destination.connections_.size(), 2U);
    EXPECT_EQ(destination.connections_[0].server_name_, "source.example");
    EXPECT_EQ(destination.connections_[0].authorities_, (std::deque<std::string>{"[2001:db8::1]", "[2001:db8::1]"}));
    EXPECT_EQ(destination.connections_[1].server_name_, "fallback.example");
    EXPECT_EQ(destination.connections_[1].authorities_, (std::deque<std::string>{"[2001:0db8:0:0:0:0:0:1]"}));
}

TEST(Ruvia, http_client_redirect_tracks_registered_uri_hosts_across_alias_updates) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer source(io, nullptr);
    routing_peer destination(io, nullptr);
    const auto source_url = "http://127.0.0.1:" + std::to_string(source.port());
    const ruvia::http_client_config initial{.base_url_ = source_url};
    run_client(io, attachment, {&source, &destination}, initial, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        const auto check = [&](std::string_view location, ruvia::http_status_code status) -> ruvia::task<void> {
            source.redirect_location_ = location;
            auto response = unwrap_client(co_await client.ref().get("/redirect").send());
            EXPECT_EQ(response.status(), status) << location;
            (void)unwrap_client(co_await response.bytes());
        };
        ruvia::http_client_config target{.alias_ = "target", .base_url_ = "http://v1.example", .dial_host_ = "127.0.0.1", .dial_port_ = destination.port()};
        co_await client.upsert(target);
        co_await check("http://[v1.example]/ip-literal", ruvia::http_status::found);
        co_await check("http://%56%31.Example:80/hit", ruvia::http_status::ok);
        co_await check("http://v1.example:0/wrong-port", ruvia::http_status::found);
        ruvia::http_client_config other{.alias_ = "before", .base_url_ = "http://other.example", .dial_host_ = "127.0.0.1", .dial_port_ = destination.port()};
        co_await client.upsert(other);
        target.base_url_ = "http://new.example:8080";
        co_await client.upsert(target);
        co_await check("http://v1.example/old", ruvia::http_status::found);
        co_await check("http://New.Example:8080/new", ruvia::http_status::ok);
        EXPECT_TRUE(client.remove("before"));
        co_await check("http://new.example:8080/rebased", ruvia::http_status::ok);
        target.base_url_ = "http://";
        target.address_validator_ = std::make_shared<const ruvia::http_client_address_validator>([](const ruvia::ip_address& ip, ruvia::port_number) {
            return ip.is_loopback();
        });
        co_await client.upsert(target);
        co_await check("http://new.example:8080/removed", ruvia::http_status::found);
        other.base_url_ = "http://AGAIN.example";
        co_await client.upsert(other);
        target.base_url_ = "http://again.example";
        co_await client.upsert(target);
        co_await check("http://again.example/restored", ruvia::http_status::ok);
        EXPECT_TRUE(client.remove("target"));
        co_await client.upsert(target);
        co_await check("http://again.example/readded", ruvia::http_status::ok);
    });
    ASSERT_EQ(destination.connections_.size(), 4U);
    EXPECT_EQ(destination.connections_[0].authorities_, (std::deque<std::string>{"v1.example"}));
    EXPECT_EQ(destination.connections_[1].authorities_, (std::deque<std::string>{"new.example:8080", "new.example:8080"}));
    EXPECT_EQ(destination.connections_[2].authorities_, (std::deque<std::string>{"again.example"}));
    EXPECT_EQ(destination.connections_[3].authorities_, (std::deque<std::string>{"AGAIN.example"}));
}

TEST(Ruvia, http_client_alias_without_a_fixed_origin_routes_each_request_to_its_authority) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer peer(io, nullptr);
    routing_peer other_peer(io, nullptr);
    const auto authority = "127.0.0.1:" + std::to_string(peer.port());
    const auto other_authority = "127.0.0.1:" + std::to_string(other_peer.port());
    peer.redirect_location_ = "http://" + other_authority + "/landing";
    ruvia::http_client_config config{.base_url_ = "http://"};
    config.request_timeout_ = 5s;
    config.address_validator_ = std::make_shared<const ruvia::http_client_address_validator>([](const ruvia::ip_address& ip, ruvia::port_number) {
        return ip == *ruvia::ip_address::try_parse("127.0.0.1");
    });
    run_client(io, attachment, {&peer, &other_peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        const auto origin_ref = client.ref();
        const auto to = [](std::string_view value) {
            ruvia::http_client_request_options options;
            options.authority_.emplace(value);
            return options;
        };
        const auto fails_with = [&](ruvia::http_client_request request) -> ruvia::task<std::optional<std::error_code>> {
            try {
                (void)unwrap_client(co_await std::move(request).send());
            } catch (const ruvia::http_client_error& error) {
                co_return error.code();
            }
            co_return std::nullopt;
        };
        bool rejected = false;
        try {
            (void)unwrap_client(co_await origin_ref.get("/").send());
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
        auto response = unwrap_client(co_await origin_ref.get("/direct").configure(to(authority)).send());
        const auto direct = unwrap_client(co_await response.bytes());
        EXPECT_EQ(direct.text(), "/direct");
        // Every dial address passes the validator.
        const auto rejected_dial = co_await fails_with(std::move(origin_ref.get("/").configure(to("127.0.0.2:" + std::to_string(peer.port())))));
        EXPECT_EQ(rejected_dial, ruvia::make_error_code(ruvia::http_client_errc::resolve_failed));
        // Without a policy a cross-origin redirect is not followed.
        auto unfollowed = unwrap_client(co_await origin_ref.get("/redirect").configure(to(authority)).send());
        EXPECT_EQ(unfollowed.status().value(), 302);
        (void)unwrap_client(co_await unfollowed.bytes());
        // An accepted origin is reached through this alias with its authority.
        auto followed = unwrap_client(co_await origin_ref.get("/redirect")
                .configure(to(authority))
                .on_redirect([](const ruvia::http_client_redirect_hop&, ruvia::stop_token) -> ruvia::task<bool> {
            co_return true;
        }).send());
        const auto landing = unwrap_client(co_await followed.bytes());
        EXPECT_EQ(landing.text(), "/landing");
    });
    ASSERT_EQ(peer.connections_.size(), 1U);
    EXPECT_EQ(peer.connections_[0].authorities_.front(), authority);
    ASSERT_EQ(other_peer.connections_.size(), 1U);
    EXPECT_EQ(other_peer.connections_[0].authorities_, (std::deque<std::string>{other_authority}));
}

TEST(Ruvia, http_client_alias_without_a_fixed_origin_requires_an_address_validator) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    EXPECT_THROW(ruvia::http_client(attachment.loop(), {.base_url_ = "http://"}), std::invalid_argument);
    ruvia::http_client_config cookies{.base_url_ = "https://"};
    cookies.address_validator_ = std::make_shared<const ruvia::http_client_address_validator>([](const ruvia::ip_address&, ruvia::port_number) {
        return true;
    });
    cookies.received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send;
    EXPECT_THROW(ruvia::http_client(attachment.loop(), cookies), std::invalid_argument);
}

TEST(Ruvia, http_client_base_url_rejects_path_without_authority) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loopback_only = std::make_shared<const ruvia::http_client_address_validator>([](const ruvia::ip_address& ip, ruvia::port_number) {
        return ip == *ruvia::ip_address::try_parse("127.0.0.1");
    });
    for (const auto url : {std::string_view("http:///"), std::string_view("https:///")}) {
        EXPECT_THROW(ruvia::http_client(attachment.loop(), {.base_url_ = url}), std::invalid_argument);
        EXPECT_THROW(ruvia::http_client(attachment.loop(), {.base_url_ = url, .address_validator_ = loopback_only}), std::invalid_argument);
    }
}

TEST(Ruvia, http_client_dial_host_capitalization_preserves_dns_snapshot) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer original_peer(io, nullptr);
    routing_peer snapshot_peer(io, nullptr);
    const ruvia::http_client_config config{.base_url_ = "http://alias.example", .dial_host_ = "::ffff:127.0.0.1", .dial_port_ = original_peer.port(), .request_timeout_ = 3s, .versions_ = {.http2_ = false}};
    run_client(io, attachment, {&original_peer, &snapshot_peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto origin_ref = client.ref();
        const std::array snapshot{ruvia::http_client_endpoint_address("127.0.0.1", snapshot_peer.port())};
        origin_ref.update_dns(snapshot);

        // Dial the differently capitalized spelling before there is a socket to reuse.
        ruvia::http_client_request_options options;
        options.dial_host_ = "::FFFF:127.0.0.1";
        auto first = unwrap_client(co_await origin_ref.get("/first").configure(std::move(options)).send());
        EXPECT_EQ(first.connection_info().remote_.port(), snapshot_peer.port());
        const auto body = unwrap_client(co_await first.bytes());
        EXPECT_EQ(body.text(), "/first");

        const auto reused_id = co_await get(client, "/second", {}, true);
        EXPECT_EQ(reused_id, first.connection_info().id_);
    });
    EXPECT_TRUE(original_peer.connections_.empty());
}

TEST(Ruvia, http_client_dns_refresh_queries_only_live_routes_and_retires_moved_connections) {
    using namespace origin_routing_tests;
    ruvia::blocking_pool lookups({.thread_count_ = 1});
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &lookups});
    routing_peer peer(io, nullptr, "0.0.0.0");
    const std::string base_url = "http://localhost:" + std::to_string(peer.port());
    ruvia::http_client_config config{.base_url_ = base_url};
    config.request_timeout_ = 5s;
    config.dns_refresh_interval_ = 30ms;
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        auto origin_ref = client.ref();
        (void)co_await ruvia::sleep_for(worker, 150ms);
        // No connection, no query.
        EXPECT_EQ(origin_ref.stats().dns_refreshes_, 0U);
        const std::array moved{ruvia::http_client_endpoint_address("127.0.0.2", peer.port())};
        origin_ref.update_dns(moved);
        auto first = unwrap_client(co_await origin_ref.get("/first").send());
        EXPECT_EQ(first.connection_info().remote_.address().to_string(), "127.0.0.2");
        (void)unwrap_client(co_await first.bytes());
        // The refresh finds localhost elsewhere and retires the moved connection.
        for (int attempt = 0; attempt != 400 && !peer.connections_[0].closed_; ++attempt) {
            (void)co_await ruvia::sleep_for(worker, 5ms);
        }
        EXPECT_TRUE(peer.connections_[0].closed_);
        EXPECT_GE(origin_ref.stats().dns_refreshes_, 1U);
        auto second = unwrap_client(co_await origin_ref.get("/second").send());
        EXPECT_NE(second.connection_info().remote_.address().to_string(), "127.0.0.2");
        (void)unwrap_client(co_await second.bytes());
    });
    lookups.join();
}

TEST(Ruvia, http_client_dns_refresh_concurrency_is_bounded_per_worker) {
    using namespace origin_routing_tests;
    ruvia::blocking_pool lookups({.thread_count_ = 1});
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &lookups});
    routing_peer peer(io, nullptr);
    const std::string base_url = "http://localhost:" + std::to_string(peer.port());
    std::array configs{ruvia::http_client_config{.alias_ = "first", .base_url_ = base_url}, ruvia::http_client_config{.alias_ = "second", .base_url_ = base_url}};
    for (auto& config : configs) {
        config.request_timeout_ = 5s;
        config.dns_refresh_interval_ = 20ms;
    }
    run_clients(attachment, {&peer}, configs, {.max_concurrent_dns_refreshes_ = 1}, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        const auto first = client.ref("first");
        const auto second = client.ref("second");
        auto a = unwrap_client(co_await first.get("/a").send());
        (void)unwrap_client(co_await a.bytes());
        auto b = unwrap_client(co_await second.get("/b").send());
        (void)unwrap_client(co_await b.bytes());
        // Hold the only lookup thread: the first refresh started stays
        // running, and every other period of either alias defers.
        const auto total_started = [&] {
            return first.stats().dns_refreshes_ + second.stats().dns_refreshes_;
        };
        const auto baseline = total_started();
        const auto started = [&] {
            return total_started() - baseline;
        };
        std::promise<void> release;
        auto released = release.get_future();
        ruvia::task_scope blocker(worker);
        blocker.spawn([](ruvia::worker_ref owner, std::future<void>& gate) -> ruvia::task<void> {
            (void)co_await ruvia::run_blocking(std::move(owner), [&gate] {
                gate.wait();
            });
        }(worker, released));
        for (int attempt = 0; attempt != 200 && started() == 0; ++attempt) {
            (void)co_await ruvia::sleep_for(worker, 5ms);
        }
        (void)co_await ruvia::sleep_for(worker, 150ms);
        EXPECT_EQ(started(), 1U);
        release.set_value();
        co_await blocker.join();
        for (int attempt = 0; attempt != 200 && started() < 3; ++attempt) {
            (void)co_await ruvia::sleep_for(worker, 5ms);
        }
        EXPECT_GE(started(), 3U);
    });
    lookups.join();
}

TEST(Ruvia, http_client_redirect_hop_observation_and_streaming_upload_redirect) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer peer(io, nullptr);
    routing_peer second_peer(io, nullptr);
    const std::string base_url = "http://127.0.0.1:" + std::to_string(peer.port());
    const std::string second_url = "http://127.0.0.1:" + std::to_string(second_peer.port());
    const std::string final_target = "/final-destination/" + std::string(512, 'x') + "?q=1";
    peer.redirect_location_ = second_url + final_target;
    std::array configs{
        ruvia::http_client_config{.alias_ = "default", .base_url_ = base_url},
        ruvia::http_client_config{.alias_ = "second", .base_url_ = second_url},
    };
    run_clients(attachment, {&peer, &second_peer}, configs, {}, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        const auto origin_ref = client.ref();
        std::vector<std::string> observed_targets;
        std::vector<std::uint16_t> observed_statuses;

        // 1) Streaming upload after write + end follows 302 -> GET and reports hop to on_redirect.
        auto upload_exchange = unwrap_client(co_await origin_ref.post("/drain-redirect")
                .on_redirect([&](const ruvia::http_client_redirect_hop& hop) {
            observed_targets.emplace_back(hop.target_url());
            observed_statuses.push_back(hop.status().value());
            EXPECT_EQ(hop.hop_index(), 0U);
            EXPECT_EQ(hop.source_target(), "/drain-redirect");
            EXPECT_TRUE(hop.cross_origin());
            EXPECT_EQ(hop.connection_info().remote_.port(), peer.port());
            return true;
        }).upload());
        check_client(co_await upload_exchange.body().write("upload-payload"));
        check_client(co_await upload_exchange.body().finish());
        auto redirected_resp = unwrap_client(co_await upload_exchange.response());
        EXPECT_EQ(redirected_resp.status(), ruvia::http_status::ok);
        const auto landed_body = unwrap_client(co_await redirected_resp.bytes());
        EXPECT_EQ(landed_body.text(), final_target);
        EXPECT_EQ(observed_targets.size(), 1U);
        if (!observed_targets.empty()) {
            EXPECT_EQ(observed_targets[0], second_url + final_target);
            EXPECT_EQ(observed_statuses[0], 302U);
        }

        // 2) Early 302 during streaming upload stops the writer and follows redirect.
        auto early_upload = unwrap_client(co_await origin_ref.post("/redirect").upload());
        auto early_resp = unwrap_client(co_await early_upload.response());
        EXPECT_FALSE(early_upload.body().writable());
        const auto early_body = unwrap_client(co_await early_resp.bytes());
        EXPECT_EQ(early_body.text(), final_target);

        // 3) Returning false from on_redirect stops following and returns the 302 response.
        auto stopped_resp = unwrap_client(co_await origin_ref.get("/redirect")
                .on_redirect([](const ruvia::http_client_redirect_hop&) {
            return false;
        }).send());
        EXPECT_EQ(stopped_resp.status(), ruvia::http_status::found);
        (void)unwrap_client(co_await stopped_resp.bytes());

        // 4) Subsequent hop connection failure reports redirect_hops() == 1 after hop 0 succeeded.
        second_peer.stop();
        bool first_hop_recorded = false;
        std::size_t failed_hop_count = 0;
        try {
            (void)unwrap_client(co_await origin_ref.get("/redirect")
                    .configure({.fresh_connection_ = true})
                    .on_redirect([&](const ruvia::http_client_redirect_hop& hop) {
                first_hop_recorded = (hop.hop_index() == 0);
                return true;
            }).send());
        } catch (const ruvia::http_client_error& error) {
            failed_hop_count = error.redirect_hops();
            EXPECT_TRUE(error.followed_redirect());
        }
        EXPECT_TRUE(first_hop_recorded);
        EXPECT_EQ(failed_hop_count, 1U);
    });
}

TEST(Ruvia, http_client_upload_redirect_preserves_its_original_configured_deadline) {
    using namespace origin_routing_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    routing_peer peer(io, nullptr);
    const std::string base_url = "http://127.0.0.1:" + std::to_string(peer.port());
    peer.redirect_location_ = base_url + "/final-destination";
    ruvia::http_client_config config{.base_url_ = base_url, .request_timeout_ = 200ms};
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        auto exchange = unwrap_client(co_await client.ref().with_options({.timeout_ = 5s}).post("/drain-redirect").upload());
        check_client(co_await exchange.body().finish());
        (void)co_await ruvia::sleep_for(worker, 400ms);
        bool timed_out = false;
        try {
            (void)unwrap_client(co_await exchange.response({.timeout_ = 5s}));
        } catch (const std::system_error& error) {
            timed_out = error.code() == std::errc::timed_out;
        }
        EXPECT_TRUE(timed_out);
    });
}

TEST(Ruvia, http_client_non_destructive_dns_resolution_preserves_active_connections) {
    using namespace origin_routing_tests;
    ruvia::blocking_pool lookups({.thread_count_ = 1});
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &lookups});
    routing_peer peer(io, nullptr, "0.0.0.0");
    const std::string base_url = "http://localhost:" + std::to_string(peer.port());
    ruvia::http_client_config config{.base_url_ = base_url};
    config.request_timeout_ = 5s;
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        auto origin_ref = client.ref();
        // A configured blocking pool must not defer syntax errors to getaddrinfo.
        EXPECT_THROW((void)origin_ref.resolve_dns("host:80"), std::invalid_argument);
        EXPECT_THROW((void)ruvia::resolve_dns(worker, "bad..name"), std::invalid_argument);
        const std::array pinned{ruvia::http_client_endpoint_address("127.0.0.2", peer.port())};
        origin_ref.update_dns(pinned);

        auto first = unwrap_client(co_await origin_ref.get("/first").send());
        EXPECT_EQ(first.connection_info().remote_.address().to_string(), "127.0.0.2");
        (void)unwrap_client(co_await first.bytes());

        // Non-destructive DNS resolution returns sorted, deduplicated addresses
        // without retiring the active 127.0.0.2 connection or changing dns_snapshot().
        const auto resolved_task = unwrap_client(co_await origin_ref.resolve_dns());
        EXPECT_FALSE(resolved_task.empty());
        EXPECT_TRUE(std::ranges::is_sorted(resolved_task));

        std::string host("localhost");
        auto resolving = ruvia::resolve_dns(worker, host);
        host.clear();
        const auto resolved_standalone = unwrap_client(co_await std::move(resolving));
        EXPECT_EQ(resolved_task, resolved_standalone);

        const auto resolved_loop = unwrap_client(co_await ruvia::resolve_dns(attachment.loop(), "127.0.0.1"));
        EXPECT_EQ(resolved_loop.size(), 1U);
        if (!resolved_loop.empty()) {
            EXPECT_EQ(resolved_loop[0].to_string(), "127.0.0.1");
        }

        EXPECT_FALSE(peer.connections_[0].closed_);
        auto second = unwrap_client(co_await origin_ref.get("/second").send());
        EXPECT_TRUE(second.connection_info().reused_);
        EXPECT_EQ(second.connection_info().remote_.address().to_string(), "127.0.0.2");
        (void)unwrap_client(co_await second.bytes());
    });
    lookups.join();
}

TEST(Ruvia, http_client_dns_resolution_keeps_the_tighter_of_relative_and_absolute_timeouts) {
    using namespace origin_routing_tests;
    ruvia::blocking_pool lookups({.thread_count_ = 1});
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &lookups});
    routing_peer peer(io, nullptr, "0.0.0.0");
    const std::string base_url = "http://localhost:" + std::to_string(peer.port());
    const ruvia::http_client_config config{.base_url_ = base_url};
    run_client(io, attachment, {&peer}, config, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        // Occupy the only lookup thread so the resolution can end only by its bound.
        std::promise<void> release;
        EXPECT_TRUE(lookups.post([released = release.get_future()]() mutable {
            (void)released.wait_for(5s);
        }).accepted());
        // A far absolute call deadline must not relax the tighter relative origin_ref timeout.
        const auto resolved = co_await client.ref().with_options({.timeout_ = 200ms}).resolve_dns("localhost", {.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now() + 1h)});
        release.set_value();
        EXPECT_FALSE(resolved.has_value());
        if (!resolved) {
            EXPECT_EQ(resolved.error().code(), std::make_error_code(std::errc::timed_out));
        }
    });
    lookups.join();
}

TEST(Ruvia, http_client_origin_ref_resolve_dns_off_worker_throws_logic_error) {
    ruvia::blocking_pool lookups({.thread_count_ = 1});
    decltype(auto) io1 = ruvia::test::new_test_io_context();
    decltype(auto) io2 = ruvia::test::new_test_io_context();
    auto attachment1 = ruvia::event_loop_attachment(io1, {.blocking_pool_ = &lookups});
    auto attachment2 = ruvia::event_loop_attachment(io2, {.blocking_pool_ = &lookups});

    const auto run1 = [&]() -> ruvia::task<void> {
        ruvia::http_client client(attachment1.loop(), {.base_url_ = "http://127.0.0.1:8089"});
        auto origin_ref = client.ref();
        const auto off_worker = [&origin_ref]() -> ruvia::task<void> {
            bool threw = false;
            try {
                (void)co_await origin_ref.resolve_dns("localhost");
            } catch (const std::logic_error&) {
                threw = true;
            }
            EXPECT_TRUE(threw);
        };
        std::exception_ptr worker2_failure;
        {
            std::jthread t2([&] {
                try {
                    ruvia::test::run_worker_tasks(attachment2, off_worker());
                } catch (...) {
                    worker2_failure = std::current_exception();
                }
            });
        }
        if (worker2_failure) {
            std::rethrow_exception(worker2_failure);
        }
        co_await client.shutdown();
    };
    ruvia::test::run_worker_tasks(attachment1, run1());
    lookups.join();
}

#if defined(RUVIA_ENABLE_HTTP3)
TEST(Ruvia, http3_client_tunnels_preserve_request_timeout_while_websockets_are_exempt) {
    using namespace origin_routing_tests;
    ruvia::blocking_pool preparation({.thread_count_ = 1});
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &preparation});
    auto loop = attachment.loop();
    ruvia::test::tcp_port_reservation https_port(io);
    ruvia::test::udp_port_reservation http3_port(io);
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");

    const auto serve_stream = [](ruvia::request_stream& stream) -> ruvia::task<void> {
        if (stream.request().protocol() == "websocket") {
            auto accepted = co_await stream.accept_websocket();
            auto* ws = accepted.session();
            if (ws == nullptr) {
                co_return;
            }
            while (const auto message = co_await ws->read()) {
                co_await ws->text(message->text());
            }
            co_return;
        }
        if (stream.tunnel_requested()) {
            auto* tunnel = co_await stream.accept_tunnel();
            if (tunnel == nullptr) {
                co_return;
            }
            while (const auto chunk = co_await tunnel->read_text()) {
                co_await tunnel->write(std::string(*chunk));
            }
            co_await tunnel->finish();
        }
    };

    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_server server(loop, {.request_stream_ = serve_stream});
        server.listen({
            .address_ = "127.0.0.1",
            .https_ = https_port.endpoint().port(),
            .http3_ = http3_port.endpoint().port(),
            .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}},
            .dispatch_ = ruvia::listener_dispatch::request_stream,
        });
        std::exception_ptr failure;
        try {
            co_await server.start();
            const std::string base_url = "https://127.0.0.1:" + std::to_string(http3_port.endpoint().port());
            ruvia::http_client_config config{
                .base_url_ = base_url,
                .read_timeout_ = 50ms,
                .request_timeout_ = 250ms,
                .versions_ = {.http1_ = false, .http2_ = false, .http3_ = true},
            };
            config.tls_.ca_file_ = identity.ca_file_;
            ruvia::http_client client(loop, config);
            std::exception_ptr client_failure;
            try {
                // 1) Accepted non-WebSocket CONNECT tunnel: exempt from read_timeout_ (50ms),
                //    but still bounded by total request_timeout_ (250ms).
                {
                    auto opened = unwrap_client(co_await client.ref().connect("echo.test:443").open());
                    auto* tunnel = opened.tunnel();
                    EXPECT_NE(tunnel, nullptr);
                    if (tunnel != nullptr) {
                        EXPECT_EQ(tunnel->protocol_version(), ruvia::http_protocol_version::http3);
                        (void)co_await ruvia::sleep_for(loop.worker(), 100ms);
                        co_await tunnel->stream().write(std::string_view("ping"));
                        EXPECT_EQ(co_await tunnel->stream().read_text(), std::optional<std::string_view>("ping"));

                        std::optional<std::error_code> timed_out;
                        try {
                            (void)co_await tunnel->stream().read();
                        } catch (const ruvia::http_client_error& error) {
                            timed_out = error.code();
                        }
                        EXPECT_EQ(timed_out, std::make_error_code(std::errc::timed_out));
                    }
                }
                // 2) Accepted HTTP/3 WebSocket: exempt from request_timeout_ (250ms) once open.
                {
                    auto ws = unwrap_client(co_await client.ref().websocket("/ws").connect());
                    (void)co_await ruvia::sleep_for(loop.worker(), 350ms);
                    co_await ws.text("still-alive");
                    const auto reply = co_await ws.read();
                    EXPECT_TRUE(reply.has_value());
                    if (reply) {
                        EXPECT_EQ(reply->text(), "still-alive");
                    }
                    co_await ws.close();
                }
            } catch (...) {
                client_failure = std::current_exception();
            }
            co_await client.shutdown();
            if (client_failure) {
                std::rethrow_exception(client_failure);
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = loop.submit(run()).take_value();
    attachment.run();
    preparation.join();
    std::move(root).take_value();
}
#endif
