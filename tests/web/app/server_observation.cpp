#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <semaphore>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ssl/context.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <openssl/ssl.h>

#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/client_tls.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/worker_pool.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#include "support/http2_hpack_fixture.h"
#endif
#if defined(RUVIA_ENABLE_HTTP3)
#include "ruvia/http3_connection.h"
#endif
#include "ruvia/http_request.h"
#include "ruvia/http_server.h"
#include "ruvia/middleware.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/router.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include <asio/ip/udp.hpp>

#include "http3_test_client.h"
#endif

namespace server_observation_test {

using namespace std::chrono_literals;

class connection_id_controller final {
public:
    RUVIA_ROUTES_BEGIN(connection_id_controller)
    RUVIA_GET("/id", id);
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> id(ruvia::context& context) {
        co_return context.text(std::to_string(context.connection().connection_id()));
    }
};

struct client_hello_copy final {
    ruvia::connection_endpoints endpoints_;
    ruvia::connection_carrier carrier_;
    bool quic_;
    std::string message_;
};

// What the observers saw, written on worker threads and read by the test.
class observed_records final {
public:
    void add(const ruvia::tls_client_hello_record& hello) {
        const auto message = hello.message();
        std::lock_guard lock(mutex_);
        client_hellos_.push_back({hello.endpoint_snapshot(), hello.carrier(), hello.quic(), std::string(reinterpret_cast<const char*>(message.data()), message.size())});
    }

#if defined(RUVIA_ENABLE_HTTP2)
    void add(const ruvia::http2_input_record& input) {
        const auto bytes = input.bytes();
        std::lock_guard lock(mutex_);
        ++http2_reads_;
        http2_input_[input.connection_id()].append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
#endif

#if defined(RUVIA_ENABLE_HTTP3)
    void add(const ruvia::http3_frame_record& frame) {
        std::lock_guard lock(mutex_);
        http3_collectors_[frame.connection_id()].observe_frame(frame.metadata());
    }

    void add(const ruvia::http3_field_record& field) {
        std::lock_guard lock(mutex_);
        http3_collectors_[field.connection_id()].observe_field(field.metadata());
    }

    [[nodiscard]] std::string http3_fingerprint(std::uint64_t connection_id) const {
        std::lock_guard lock(mutex_);
        const auto found = http3_collectors_.find(connection_id);
        if (found == http3_collectors_.end() || !found->second.complete()) {
            return {};
        }
        return std::string(found->second.fingerprint());
    }
#endif
    [[nodiscard]] std::vector<client_hello_copy> client_hellos(std::uint64_t connection_id) const {
        std::lock_guard lock(mutex_);
        std::vector<client_hello_copy> result;
        for (const auto& hello : client_hellos_) {
            if (hello.endpoints_.connection_id() == connection_id) {
                result.push_back(hello);
            }
        }
        return result;
    }

    [[nodiscard]] std::string http2_input(std::uint64_t connection_id) const {
        std::lock_guard lock(mutex_);
        const auto found = http2_input_.find(connection_id);
        return found == http2_input_.end() ? std::string() : found->second;
    }

    [[nodiscard]] std::pair<std::size_t, std::size_t> counts() const {
        std::lock_guard lock(mutex_);
        return {client_hellos_.size(), http2_reads_};
    }

private:
    mutable std::mutex mutex_;
    std::vector<client_hello_copy> client_hellos_;
    std::map<std::uint64_t, std::string> http2_input_;
    std::size_t http2_reads_{0};
#if defined(RUVIA_ENABLE_HTTP3)
    std::map<std::uint64_t, ruvia::http3_fingerprint_collector> http3_collectors_;
#endif
};

observed_records& records() {
    static observed_records value;
    return value;
}

std::binary_semaphore& started() {
    static std::binary_semaphore value{0};
    return value;
}

[[nodiscard]] std::uint64_t parse_connection_id(std::string_view text) {
    if (text.empty()) {
        throw std::runtime_error("connection id response is empty");
    }
    return std::stoull(std::string(text));
}

// The 24-bit handshake length (RFC 9846 §4) covers everything after the header.
[[nodiscard]] bool well_formed_client_hello(std::string_view message) {
    if (message.size() < 4 || static_cast<unsigned char>(message[0]) != 1) {
        return false;
    }
    const auto length = (std::size_t{static_cast<unsigned char>(message[1])} << 16) | (std::size_t{static_cast<unsigned char>(message[2])} << 8) | std::size_t{static_cast<unsigned char>(message[3])};
    return length == message.size() - 4;
}

void capture_sent_client_hello(int writing, int, int content_type, const void* bytes, std::size_t size, SSL*, void* argument) {
    if (writing != 0 && content_type == SSL3_RT_HANDSHAKE && size >= 4 && *static_cast<const unsigned char*>(bytes) == SSL3_MT_CLIENT_HELLO) {
        static_cast<std::vector<std::string>*>(argument)->emplace_back(static_cast<const char*>(bytes), size);
    }
}

struct tls_exchange final {
    std::uint64_t connection_id_{};
    std::uint16_t client_port_{};
    // Every ClientHello the client wrote, as it wrote them.
    std::vector<std::string> client_hellos_;
};

// One HTTP/1.1 GET /id over TLS. `groups` with a first group the server does
// not support makes the server answer with a HelloRetryRequest.
tls_exchange https_connection_id(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint, const char* groups) {
    asio::ssl::context client(asio::ssl::context::tls_client);
    client.set_verify_mode(asio::ssl::verify_none);
    tls_exchange result;
    std::vector<std::string> client_hellos;
    asio::ssl::stream<asio::ip::tcp::socket> stream(io, client);
    SSL_set_msg_callback(stream.native_handle(), capture_sent_client_hello);
    SSL_set_msg_callback_arg(stream.native_handle(), &client_hellos);
    static constexpr unsigned char alpn[] = {8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
    if (SSL_set_alpn_protos(stream.native_handle(), alpn, sizeof(alpn)) != 0 || SSL_set_tlsext_host_name(stream.native_handle(), "localhost") != 1 || (groups != nullptr && SSL_set1_groups_list(stream.native_handle(), groups) != 1)) {
        throw std::runtime_error("cannot configure the TLS test client");
    }
    stream.next_layer().connect(endpoint);
    result.client_port_ = stream.next_layer().local_endpoint().port();
    stream.handshake(asio::ssl::stream_base::client);
    asio::write(stream, asio::buffer(std::string_view("GET /id HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")));
    std::string response;
    std::array<char, 1024> buffer;
    asio::error_code error;
    while (!error) {
        const auto size = stream.read_some(asio::buffer(buffer), error);
        response.append(buffer.data(), size);
    }
    const auto body = response.find("\r\n\r\n");
    if (!response.starts_with("HTTP/1.1 200 ") || body == std::string::npos) {
        throw std::runtime_error("HTTPS connection id request failed");
    }
    result.connection_id_ = parse_connection_id(std::string_view(response).substr(body + 4));
    result.client_hellos_ = std::move(client_hellos);
    return result;
}

#if defined(RUVIA_ENABLE_HTTP2)
// The client connection preface, its SETTINGS and GET /id on stream 1.
std::string http2_opening(std::string_view scheme) {
    std::string block;
    ruvia::test::hpack_encoder::encode_header(block, ":method", "GET");
    ruvia::test::hpack_encoder::encode_header(block, ":scheme", scheme);
    ruvia::test::hpack_encoder::encode_header(block, ":authority", "localhost");
    ruvia::test::hpack_encoder::encode_header(block, ":path", "/id");
    std::string wire(ruvia::http2_client_preface);
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
    // END_STREAM | END_HEADERS.
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 1, block);
    return std::string(wire);
}

// Sends the opening and returns the DATA of stream 1 up to END_STREAM.
template <typename stream_type>
std::uint64_t http2_connection_id(stream_type& stream, std::string_view opening) {
    asio::write(stream, asio::buffer(opening));
    std::string body;
    for (;;) {
        const auto frame = ruvia::test::read_frame(stream);
        if (frame.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data) && frame.header_.stream_id_ == 1) {
            body += frame.payload_;
            if ((frame.header_.flags_ & 0x1) != 0) {
                return parse_connection_id(body);
            }
        }
    }
}

struct http2_exchange final {
    std::uint64_t connection_id_;
    std::string opening_;
};

http2_exchange cleartext_http2_connection_id(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint) {
    asio::ip::tcp::socket socket(io);
    socket.connect(endpoint);
    auto opening = http2_opening("http");
    const auto id = http2_connection_id(socket, opening);
    return {id, std::move(opening)};
}

http2_exchange tls_http2_connection_id(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint) {
    asio::ssl::context client(asio::ssl::context::tls_client);
    client.set_verify_mode(asio::ssl::verify_none);
    asio::ssl::stream<asio::ip::tcp::socket> stream(io, client);
    static constexpr unsigned char alpn[] = {2, 'h', '2'};
    if (SSL_set_alpn_protos(stream.native_handle(), alpn, sizeof(alpn)) != 0 || SSL_set_tlsext_host_name(stream.native_handle(), "localhost") != 1) {
        throw std::runtime_error("cannot configure the h2 test client");
    }
    stream.next_layer().connect(endpoint);
    stream.handshake(asio::ssl::stream_base::client);
    auto opening = http2_opening("https");
    const auto id = http2_connection_id(stream, opening);
    return {id, std::move(opening)};
}
#endif

#if defined(RUVIA_ENABLE_HTTP3)
std::uint64_t http3_connection_id(std::uint16_t port, const ruvia::test::tls_identity& identity) {
    ruvia::test::http3_test_client client({asio::ip::address_v4::loopback(), port}, identity.ca_file_, "localhost", 5s);
    const auto response = client.request("GET", "/id");
    if (response.status_ != 200) {
        throw std::runtime_error("HTTP/3 connection id request failed");
    }
    return parse_connection_id(response.body_);
}
#endif

// One application with cleartext, HTTPS and HTTP/3 services on two workers.
// The first run observes: every ClientHello (TLS over TCP, including the
// second one after a HelloRetryRequest, and QUIC) arrives as the exact bytes
// the client sent, tagged with the connection_info::connection_id() its requests see, and the
// HTTP/2 input of each connection (TLS ALPN h2 and cleartext prior knowledge)
// concatenates to exactly what the client wrote, preface first. The second
// run, with both observers cleared, serves the same requests and records
// nothing.
TEST(Ruvia, server_observers_see_client_hellos_and_http2_input_by_connection_id) {
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation http_reservation(io);
    ruvia::test::tcp_port_reservation https_reservation(io);
    const auto http_endpoint = http_reservation.endpoint();
    const auto https_endpoint = https_reservation.endpoint();
    ruvia::listen_config listener{
        .address_ = "127.0.0.1",
        .http_ = http_endpoint.port(),
        .https_ = https_endpoint.port(),
        .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}},
    };
#if defined(RUVIA_ENABLE_HTTP3)
    ruvia::test::udp_port_reservation udp_reservation(io);
    const auto http3_port = udp_reservation.endpoint().port();
    listener.http3_ = http3_port;
#endif

    auto& app = ruvia::app();
    app.set_workers({.worker_count_ = 2})
        .set_listeners({listener})
        .add_start_hook([] {
        started().release();
    });
    ruvia::http_server_callbacks observers{
        .tls_client_hello_ = [](const ruvia::tls_client_hello_record& hello) noexcept {
        records().add(hello);
    },
#if defined(RUVIA_ENABLE_HTTP2)
        .http2_input_ = [](const ruvia::http2_input_record& input) noexcept {
        records().add(input);
    },
#endif
    };
#if defined(RUVIA_ENABLE_HTTP3)
    observers.http3_frame_ = [](const ruvia::http3_frame_record& frame) noexcept {
        records().add(frame);
    };
    observers.http3_field_ = [](const ruvia::http3_field_record& field) noexcept {
        records().add(field);
    };
#endif
    app.set_callbacks(std::move(observers));

    std::set<std::uint64_t> connection_ids;
    {
        ruvia::test::app_run runner(app);
        ASSERT_TRUE(started().try_acquire_for(10s));
        EXPECT_THROW(app.set_callbacks({}), std::logic_error);

        for (const char* groups : {static_cast<const char*>(nullptr), "brainpoolP256r1tls13:X25519"}) {
            const auto exchange = https_connection_id(io, https_endpoint, groups);
            EXPECT_TRUE(connection_ids.insert(exchange.connection_id_).second);
            EXPECT_EQ(exchange.client_hellos_.size(), groups == nullptr ? 1U : 2U);
            const auto hellos = records().client_hellos(exchange.connection_id_);
            ASSERT_EQ(hellos.size(), exchange.client_hellos_.size());
            for (std::size_t i = 0; i < hellos.size(); ++i) {
                EXPECT_TRUE(well_formed_client_hello(hellos[i].message_));
                EXPECT_EQ(hellos[i].message_, exchange.client_hellos_[i]);
                EXPECT_EQ(hellos[i].carrier_, ruvia::connection_carrier::tcp);
                EXPECT_FALSE(hellos[i].quic_);
                EXPECT_EQ(hellos[i].endpoints_.local().address().to_string(), "127.0.0.1");
                EXPECT_EQ(hellos[i].endpoints_.local().port(), https_endpoint.port());
                EXPECT_EQ(hellos[i].endpoints_.remote().address().to_string(), "127.0.0.1");
                EXPECT_EQ(hellos[i].endpoints_.remote().port(), exchange.client_port_);
            }
        }

#if defined(RUVIA_ENABLE_HTTP2)
        for (const auto& exchange : {cleartext_http2_connection_id(io, http_endpoint), tls_http2_connection_id(io, https_endpoint)}) {
            EXPECT_TRUE(connection_ids.insert(exchange.connection_id_).second);
            const auto input = records().http2_input(exchange.connection_id_);
            EXPECT_TRUE(input.starts_with(ruvia::http2_client_preface));
            EXPECT_EQ(input, exchange.opening_);
        }
#endif

#if defined(RUVIA_ENABLE_HTTP3)
        const auto quic_id = http3_connection_id(http3_port, identity);
        EXPECT_TRUE(connection_ids.insert(quic_id).second);
        // QUIC carries the ClientHello in CRYPTO frames; the observer sees the
        // reassembled message once.
        const auto hellos = records().client_hellos(quic_id);
        ASSERT_EQ(hellos.size(), 1U);
        EXPECT_EQ(hellos[0].carrier_, ruvia::connection_carrier::quic);
        EXPECT_TRUE(hellos[0].quic_);
        EXPECT_TRUE(well_formed_client_hello(hellos[0].message_));
        EXPECT_EQ(hellos[0].endpoints_.local().address().to_string(), "127.0.0.1");
        EXPECT_EQ(hellos[0].endpoints_.local().port(), http3_port);
        EXPECT_EQ(hellos[0].endpoints_.remote().address().to_string(), "127.0.0.1");
        EXPECT_FALSE(records().http3_fingerprint(quic_id).empty());
#endif
        app.request_stop();
        runner.join();
    }
    EXPECT_EQ(connection_ids.count(0), 0U);

    const auto observed = records().counts();
    app.set_callbacks({});
    {
        ruvia::test::app_run runner(app);
        ASSERT_TRUE(started().try_acquire_for(10s));
        EXPECT_NE(https_connection_id(io, https_endpoint, nullptr).connection_id_, 0U);
#if defined(RUVIA_ENABLE_HTTP2)
        EXPECT_NE(cleartext_http2_connection_id(io, http_endpoint).connection_id_, 0U);
        EXPECT_NE(tls_http2_connection_id(io, https_endpoint).connection_id_, 0U);
#endif
#if defined(RUVIA_ENABLE_HTTP3)
        EXPECT_NE(http3_connection_id(http3_port, identity), 0U);
#endif
        app.request_stop();
        runner.join();
    }
    EXPECT_EQ(records().counts(), observed);
}

}  // namespace server_observation_test

namespace {

template <typename address_type>
concept can_format_rate_limit_address_key = requires(address_type&& address, std::span<char, ruvia::rate_limit_key_buffer_bytes> buffer) {
    ruvia::format_rate_limit_address_key(std::forward<address_type>(address), buffer);
};

static_assert(can_format_rate_limit_address_key<const std::string&>);
static_assert(can_format_rate_limit_address_key<std::string_view>);
static_assert(can_format_rate_limit_address_key<ruvia::ip_address>);
static_assert(!can_format_rate_limit_address_key<std::string>);

}  // namespace

TEST(Ruvia, standalone_sliding_window_rate_limiter_and_address_key_canonicalization) {
    std::array<char, ruvia::rate_limit_key_buffer_bytes> buf1{};
    std::array<char, ruvia::rate_limit_key_buffer_bytes> buf2{};
    const auto k1 = ruvia::format_rate_limit_address_key("2001:db8:1:2::1", buf1);
    const auto k2 = ruvia::format_rate_limit_address_key("2001:db8:1:2::ffff", buf2);
    EXPECT_EQ(k1, k2);

    const auto v4 = ruvia::format_rate_limit_address_key("192.0.2.9", buf1);
    const auto mapped = ruvia::format_rate_limit_address_key("::ffff:192.0.2.9", buf2);
    EXPECT_EQ(v4, mapped);
    EXPECT_EQ(v4.data(), buf1.data());

    const std::string unparsed = "local-transport";
    EXPECT_EQ(ruvia::format_rate_limit_address_key(unparsed, buf1).data(), unparsed.data());

    ruvia::sliding_window_rate_limiter limiter({
        .rule_ = {.max_requests_ = 2, .window_ = std::chrono::seconds(10)},
        .capacity_per_worker_ = 64,
    });
    const auto t0 = std::chrono::steady_clock::now();
    const auto ip = *ruvia::ip_address::try_parse("203.0.113.5");
    const auto d1 = limiter.decide(ip, t0);
    EXPECT_TRUE(d1.allowed());
    EXPECT_EQ(d1.limit(), 2U);
    EXPECT_EQ(d1.remaining(), 1U);

    // The standalone address and arbitrary-key overloads share one namespace.
    const auto d2 = limiter.decide("203.0.113.5", t0);
    EXPECT_TRUE(d2.allowed());
    EXPECT_EQ(d2.remaining(), 0U);

    const auto d3 = limiter.decide(ip, t0);
    EXPECT_FALSE(d3.allowed());
    EXPECT_GE(d3.retry_after_seconds(), 1U);

    ruvia::http_response resp;
    ruvia::apply_rate_limit_headers(resp, d3);
    EXPECT_TRUE(resp.header("Retry-After").has_value());
    EXPECT_EQ(resp.header("X-RateLimit-Limit"), std::optional<std::string_view>("2"));
    EXPECT_EQ(resp.header("X-RateLimit-Remaining"), std::optional<std::string_view>("0"));
}

TEST(Ruvia, rate_limiter_preserves_long_scoped_and_binary_user_keys) {
    using namespace std::chrono_literals;
    const std::chrono::steady_clock::time_point now{};
    const ruvia::rate_limit_rule rule{.max_requests_ = 1, .window_ = 1s};
    ruvia::sliding_window_rate_limiter limiter(8);
    const ruvia::ip_address scoped("fe80::1%4294967295");
    EXPECT_TRUE(limiter.decide(scoped, rule, 1, now).allowed());
    EXPECT_FALSE(limiter.decide("v6s/fe800000000000000000000000000001/4294967295", rule, 1, now).allowed());

    std::string key(64, '\0');
    EXPECT_TRUE(limiter.decide(key, rule, 1, now).allowed());
    key.back() = 'a';
    EXPECT_TRUE(limiter.decide(key, rule, 1, now).allowed());
    EXPECT_FALSE(limiter.decide(key, rule, 1, now).allowed());
}

TEST(Ruvia, rate_limiter_remaining_counts_admissions_with_partial_window_weight) {
    using namespace std::chrono_literals;
    const std::chrono::steady_clock::time_point start{1h};
    ruvia::sliding_window_rate_limiter limiter({.rule_ = {.max_requests_ = 2, .window_ = 10s}});
    constexpr std::string_view key = "reports";

    ASSERT_TRUE(limiter.decide(key, start).allowed());
    // The earlier request still weighs half a request. After this admission,
    // the estimate is 1.5 and one more request can still be admitted.
    const auto recovered = limiter.decide(key, start + 15s);
    ASSERT_TRUE(recovered.allowed());
    EXPECT_EQ(recovered.remaining(), 1U);
    const auto last = limiter.decide(key, start + 16s);
    ASSERT_TRUE(last.allowed());
    EXPECT_EQ(last.remaining(), 0U);
    EXPECT_FALSE(limiter.decide(key, start + 17s).allowed());
    EXPECT_TRUE(limiter.decide(key, start + 21s).allowed());
}

TEST(Ruvia, rate_limiter_retry_tracks_a_reduced_limit_in_the_same_scope) {
    using namespace std::chrono_literals;
    const std::chrono::steady_clock::time_point start{};
    ruvia::sliding_window_rate_limiter limiter(1);
    const ruvia::rate_limit_rule original{.max_requests_ = 4, .window_ = 4s};
    for (std::size_t i = 0; i < original.max_requests_; ++i) {
        ASSERT_TRUE(limiter.decide("key", original, 1, start).allowed());
    }
    const ruvia::rate_limit_rule reduced{.max_requests_ = 1, .window_ = 4s};
    const auto refusal = limiter.decide("key", reduced, 1, start);
    ASSERT_FALSE(refusal.allowed());
    // After the first window, four admissions must fade to strictly below one.
    EXPECT_EQ(refusal.retry_after_ms(), 7001U);
    EXPECT_EQ(refusal.reset_after_ms(), 8000U);
    EXPECT_FALSE(limiter.decide("key", reduced, 1, start + 7s).allowed());
    EXPECT_TRUE(limiter.decide("key", reduced, 1, start + 7001ms).allowed());
}

TEST(Ruvia, rate_limiter_reclaims_slots_using_the_latest_window) {
    using namespace std::chrono_literals;
    const std::chrono::steady_clock::time_point start{};
    const ruvia::rate_limit_rule short_rule{.max_requests_ = 2, .window_ = 1s};
    const ruvia::rate_limit_rule long_rule{.max_requests_ = 2, .window_ = 4s};
    ruvia::sliding_window_rate_limiter limiter(1);
    ASSERT_TRUE(limiter.decide("key", short_rule, 1, start).allowed());
    ASSERT_TRUE(limiter.decide("key", long_rule, 1, start).allowed());
    EXPECT_FALSE(limiter.decide("other", long_rule, 1, start + 2s).allowed());
    EXPECT_TRUE(limiter.decide("other", long_rule, 1, start + 8s).allowed());
    ASSERT_TRUE(limiter.decide("other", short_rule, 1, start + 8s).allowed());
    EXPECT_TRUE(limiter.decide("key", short_rule, 1, start + 10s).allowed());
}

TEST(Ruvia, rate_limiter_preserves_elapsed_time_across_the_clock_range) {
    using namespace std::chrono;
    const auto start = (steady_clock::time_point::min)();
    const auto end = (steady_clock::time_point::max)();
    ruvia::sliding_window_rate_limiter short_limiter(1);
    const ruvia::rate_limit_rule short_window{.max_requests_ = 1, .window_ = milliseconds{1}};
    ASSERT_TRUE(short_limiter.decide("key", short_window, 1, start).allowed());
    EXPECT_TRUE(short_limiter.decide("key", short_window, 1, end).allowed());

    const auto whole_milliseconds = duration_cast<milliseconds>((steady_clock::duration::max)());
    const auto boundary = start + whole_milliseconds + milliseconds{1};
    const auto first_available = boundary + milliseconds{1};
    const ruvia::rate_limit_rule wide_window{.max_requests_ = 1, .window_ = whole_milliseconds + milliseconds{1}};
    ruvia::sliding_window_rate_limiter wide_limiter(1);
    ASSERT_TRUE(wide_limiter.decide("key", wide_window, 1, start).allowed());
    const auto rejected = wide_limiter.decide("key", wide_window, 1, first_available - steady_clock::duration{1});
    EXPECT_FALSE(rejected.allowed());
    EXPECT_EQ(rejected.retry_after_ms(), 1U);
    EXPECT_TRUE(wide_limiter.decide("key", wide_window, 1, first_available).allowed());

    // Scope 0 is isolated from scope 2 (and from the default unscoped bucket).
    ruvia::sliding_window_rate_limiter scoped_limiter({
        .rule_ = {.max_requests_ = 1, .window_ = seconds{10}},
        .capacity_per_worker_ = 16,
    });
    const auto now = steady_clock::now();
    EXPECT_TRUE(scoped_limiter.decide("client-a", now).allowed());
    EXPECT_FALSE(scoped_limiter.decide("client-a", now).allowed());
    EXPECT_TRUE(scoped_limiter.decide("client-a", {.max_requests_ = 1, .window_ = seconds{10}}, 0, now).allowed());
    EXPECT_FALSE(scoped_limiter.decide("client-a", {.max_requests_ = 1, .window_ = seconds{10}}, 0, now).allowed());
    EXPECT_TRUE(scoped_limiter.decide("client-a", {.max_requests_ = 1, .window_ = seconds{10}}, 2, now).allowed());
    EXPECT_FALSE(scoped_limiter.decide("client-a", {.max_requests_ = 1, .window_ = seconds{10}}, 2, now).allowed());
}

namespace server_observation_access_test {

struct captured_access final {
    std::string method_{};
    std::string path_{};
    std::string route_pattern_{};
    ruvia::http_status_code status_{ruvia::http_status::ok};
    std::uint64_t bytes_sent_{0};
    std::vector<std::pair<std::string, std::string>> attributes_{};
};

void build_access_router(std::unique_ptr<ruvia::router>& target, const ruvia::worker_ref& worker) {
    target = std::make_unique<ruvia::router>(worker);
    target->get("/users/:id", [](ruvia::context& c) -> ruvia::task<ruvia::http_response> {
        std::string body("user-");
        body.append(c.request().param("id").value_or(""));
        co_return c.text(std::move(body));
    });
    target->freeze();
}

void build_metrics_router(std::unique_ptr<ruvia::router>& target, const ruvia::worker_ref& worker) {
    target = std::make_unique<ruvia::router>(worker);
    target->get("/metrics", [](ruvia::context& c) -> ruvia::task<ruvia::http_response> {
        auto* const metrics = c.worker_services().io_metrics();
        {
            const ruvia::scoped_request_io_timer first(metrics, "search");
        }
        {
            const ruvia::scoped_request_io_timer second(metrics, "search");
        }
        {
            const ruvia::scoped_request_io_timer third(metrics, "db");
        }
        co_return c.text("ok");
    });
    target->freeze();
}

ruvia::task<void> start_access_server(ruvia::event_loop_ref loop, std::unique_ptr<ruvia::http_server>& server, std::unique_ptr<ruvia::router>& standalone_router, std::mutex& mutex, std::vector<captured_access>& logs, std::uint16_t port) {
    server = std::make_unique<ruvia::http_server>(loop, ruvia::http_server_callbacks{
                                                            .request_stream_ = [&](ruvia::request_stream& stream) {
        return standalone_router->dispatch(stream);
    },
                                                            .access_ = [&](const ruvia::access_log_record& record) noexcept {
        try {
            captured_access entry{
                .method_ = std::string(record.method()),
                .path_ = std::string(record.path()),
                .route_pattern_ = std::string(record.route_pattern()),
                .status_ = record.status(),
                .bytes_sent_ = record.bytes_sent(),
            };
            for (const auto& attr : record.attributes()) {
                entry.attributes_.emplace_back(std::string(attr.key_), std::string(attr.value_));
            }
            std::lock_guard lock(mutex);
            logs.push_back(std::move(entry));
        } catch (...) {
        }
    },
                                                        });
    server->append_listener({.address_ = "127.0.0.1", .http_ = port});
    co_await server->start();
}

ruvia::task<void> start_metrics_server(ruvia::event_loop_ref loop, std::unique_ptr<ruvia::http_server>& server, std::unique_ptr<ruvia::router>& standalone_router, std::mutex& mutex, std::size_t& entry_count, std::size_t& search_count, std::size_t& db_count, std::size_t& missing_count, std::uint16_t port) {
    server = std::make_unique<ruvia::http_server>(loop, ruvia::http_server_callbacks{
                                                            .request_stream_ = [&](ruvia::request_stream& stream) {
        return standalone_router->dispatch(stream);
    },
                                                            .access_ = [&](const ruvia::access_log_record& record) noexcept {
        std::lock_guard lock(mutex);
        entry_count = record.outbound_io().size();
        search_count = record.outbound_io("search").count_;
        db_count = record.outbound_io("db").count_;
        missing_count = record.outbound_io("missing").count_;
    },
                                                        });
    server->append_listener({.address_ = "127.0.0.1", .http_ = port});
    co_await server->start();
}

ruvia::task<void> shutdown_access_server(std::unique_ptr<ruvia::http_server>& server, std::unique_ptr<ruvia::router>& standalone_router) {
    co_await server->shutdown();
    server.reset();
    standalone_router.reset();
}

ruvia::task<void> run_sync(std::function<void()> fn) {
    fn();
    co_return;
}

}  // namespace server_observation_access_test

TEST(Ruvia, access_log_record_exposes_observability_fields_and_attributes) {
    using server_observation_access_test::captured_access;

    std::mutex mutex;
    std::vector<captured_access> logs;

    ruvia::worker_pool pool({.loop_count_ = 1});
    pool.start();
    const auto loop = pool.loop(0);

    std::unique_ptr<ruvia::router> standalone_router;
    loop.submit(server_observation_access_test::run_sync([&] {
        server_observation_access_test::build_access_router(standalone_router, loop.worker());
    }))
        .take_value()
        .take_value();

    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    const auto endpoint = port.endpoint();

    std::unique_ptr<ruvia::http_server> server;
    loop.submit(server_observation_access_test::start_access_server(loop, server, standalone_router, mutex, logs, endpoint.port())).take_value().take_value();

    const auto response = ruvia::test::exchange(io, endpoint, "GET /users/42 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(response.starts_with("HTTP/1.1 200"));
    EXPECT_TRUE(response.ends_with("user-42"));

    loop.submit(server_observation_access_test::shutdown_access_server(server, standalone_router)).take_value().take_value();
    pool.request_stop();
    pool.join();

    std::lock_guard lock(mutex);
    ASSERT_EQ(logs.size(), 1U);
    EXPECT_EQ(logs[0].method_, "GET");
    EXPECT_EQ(logs[0].path_, "/users/42");
    EXPECT_EQ(logs[0].status_, ruvia::http_status::ok);
    if (!logs[0].route_pattern_.empty()) {
        EXPECT_EQ(logs[0].route_pattern_, "/users/:id");
    }
    for (const auto& [key, value] : logs[0].attributes_) {
        EXPECT_FALSE(key.empty());
        (void)value;
    }
}

template <typename string_type>
concept can_record_io_category = requires(ruvia::request_io_metrics& metrics, string_type&& category) {
    metrics.record(std::forward<string_type>(category), 1);
};
template <typename record_type>
concept can_call_rvalue_method = requires(record_type&& record) { std::move(record).method(); };
template <typename record_type>
concept can_call_rvalue_path = requires(record_type&& record) { std::move(record).path(); };
template <typename record_type>
concept can_call_rvalue_outbound_io = requires(record_type&& record) { std::move(record).outbound_io(); };
template <typename record_type>
concept can_call_rvalue_route_pattern = requires(record_type&& record) { std::move(record).route_pattern(); };
template <typename record_type>
concept can_call_rvalue_attributes = requires(record_type&& record) { std::move(record).attributes(); };

static_assert(!std::is_constructible_v<ruvia::native_tls_context_scope, std::string&&, std::uint64_t>);
static_assert(!std::is_constructible_v<ruvia::scoped_request_io_timer, ruvia::request_io_metrics*, std::string&&>);
static_assert(!can_record_io_category<std::string&&>);
static_assert(!can_call_rvalue_method<ruvia::access_log_record>);
static_assert(!can_call_rvalue_path<ruvia::access_log_record>);
static_assert(!can_call_rvalue_outbound_io<ruvia::access_log_record>);
static_assert(!can_call_rvalue_route_pattern<ruvia::access_log_record>);
static_assert(!can_call_rvalue_attributes<ruvia::access_log_record>);

TEST(Ruvia, access_log_records_generalized_outbound_io_metrics_by_category) {
    ruvia::worker_pool pool({.loop_count_ = 1});
    pool.start();
    auto loop = pool.loop(0);

    std::unique_ptr<ruvia::router> standalone_router;
    loop.submit(server_observation_access_test::run_sync([&] {
        server_observation_access_test::build_metrics_router(standalone_router, loop.worker());
    }))
        .take_value()
        .take_value();

    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    const auto endpoint = port.endpoint();

    std::mutex mutex;
    std::size_t entry_count = 0;
    std::size_t search_count = 0;
    std::size_t db_count = 0;
    std::size_t missing_count = 99;

    std::unique_ptr<ruvia::http_server> server;
    loop.submit(server_observation_access_test::start_metrics_server(loop, server, standalone_router, mutex, entry_count, search_count, db_count, missing_count, endpoint.port())).take_value().take_value();

    const auto response = ruvia::test::exchange(io, endpoint, "GET /metrics HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(response.starts_with("HTTP/1.1 200"));

    loop.submit(server_observation_access_test::shutdown_access_server(server, standalone_router)).take_value().take_value();
    pool.request_stop();
    pool.join();

    std::lock_guard lock(mutex);
    EXPECT_EQ(entry_count, 2U);
    EXPECT_EQ(search_count, 2U);
    EXPECT_EQ(db_count, 1U);
    EXPECT_EQ(missing_count, 0U);
}
