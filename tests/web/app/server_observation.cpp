#include <map>
#include <set>
#include <variant>

#include "request_stream_fixture.h"
#include "ruvia/connection_info.h"
#include "ruvia/http_request.h"
#include "ruvia/rate_limiting.h"
#include "transport/tls/client_tls.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#include "support/http2_hpack_fixture.h"
#endif
#if defined(RUVIA_ENABLE_HTTP3)
#include <asio/ip/udp.hpp>

#include "http3_test_client.h"
#include "ruvia/http3_connection.h"
#endif

namespace server_observation_test {

using namespace std::chrono_literals;
using namespace request_stream_test;

struct client_hello_copy final {
    ruvia::connection_endpoints endpoints_;
    ruvia::connection_carrier carrier_;
    bool quic_;
    std::string message_;
};

#if defined(RUVIA_ENABLE_HTTP2)
struct h2_frame_observation final {
    std::vector<ruvia::http2_frame_metadata> frames_;
    std::vector<std::string> pseudo_names_;
    std::vector<std::uint64_t> first_frames_;
    std::size_t begins_{0}, ends_{0};
};
#endif

class observed_records final {
public:
    void add(const ruvia::tls_client_hello_record& hello) {
        const auto msg = hello.message();
        std::lock_guard lock(mutex_);
        client_hellos_.push_back({hello.endpoint_snapshot(), hello.carrier(), hello.quic(), std::string(reinterpret_cast<const char*>(msg.data()), msg.size())});
    }
#if defined(RUVIA_ENABLE_HTTP2)
    void add(const ruvia::http2_input_record& input) {
        const auto bytes = input.bytes();
        std::lock_guard lock(mutex_);
        ++http2_reads_;
        http2_input_[input.connection_id()].append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
    void add(const ruvia::http2_frame_record& record) {
        std::lock_guard lock(mutex_);
        h2_frames_[record.connection_id()].frames_.push_back(record.metadata());
    }
    void add(const ruvia::http2_headers_record& record) {
        std::lock_guard lock(mutex_);
        auto& out = h2_frames_[record.connection_id()];
        const auto& md = record.metadata();
        if (md.phase_ == ruvia::http_field_observation_phase::begin) {
            ++out.begins_;
        } else if (md.phase_ == ruvia::http_field_observation_phase::end) {
            ++out.ends_;
        } else if (md.name_.starts_with(':')) {
            out.pseudo_names_.emplace_back(md.name_);
            out.first_frames_.push_back(md.first_frame_observation_sequence_);
        }
    }
    [[nodiscard]] std::string http2_input(std::uint64_t id) const {
        std::lock_guard lock(mutex_);
        const auto it = http2_input_.find(id);
        return it == http2_input_.end() ? std::string{} : it->second;
    }
    [[nodiscard]] h2_frame_observation h2_frames(std::uint64_t id) const {
        std::lock_guard lock(mutex_);
        return h2_frames_.at(id);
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
    [[nodiscard]] std::string http3_fingerprint(std::uint64_t id) const {
        std::lock_guard lock(mutex_);
        const auto it = http3_collectors_.find(id);
        return (it == http3_collectors_.end() || !it->second.complete()) ? std::string{} : std::string(it->second.fingerprint());
    }
#endif
    [[nodiscard]] std::vector<client_hello_copy> client_hellos(std::uint64_t id) const {
        std::lock_guard lock(mutex_);
        std::vector<client_hello_copy> out;
        for (const auto& h : client_hellos_) {
            if (h.endpoints_.connection_id() == id) {
                out.push_back(h);
            }
        }
        return out;
    }
    [[nodiscard]] std::pair<std::size_t, std::size_t> counts() const {
        std::lock_guard lock(mutex_);
        return {client_hellos_.size(), http2_reads_};
    }

private:
    mutable std::mutex mutex_;
    std::vector<client_hello_copy> client_hellos_;
    std::size_t http2_reads_{0};
#if defined(RUVIA_ENABLE_HTTP2)
    std::map<std::uint64_t, std::string> http2_input_;
    std::map<std::uint64_t, h2_frame_observation> h2_frames_;
#endif
#if defined(RUVIA_ENABLE_HTTP3)
    std::map<std::uint64_t, ruvia::http3_fingerprint_collector> http3_collectors_;
#endif
};

group_host make_observer_group(const ruvia::listen_config& listener, observed_records* sink, bool typed_h2 = false) {
    return group_host(
        2,
        [sink, typed_h2](const ruvia::worker_ref& worker) {
        auto routes = std::make_shared<ruvia::router>(worker);
        class id_controller final {
        public:
            static void routes(ruvia::routes& r) {
                r.get("/id", &id_controller::id);
            }

        private:
            ruvia::task<ruvia::http_response> id(ruvia::buffered_context& c) {
                co_return ruvia::response::text(std::to_string(c.transport().connection().connection_id()));
            }
        };
        routes->controller<id_controller>();
        routes->freeze();
        ruvia::http_server_callbacks cb{.request_stream_ = [r = std::move(routes)](ruvia::request_stream& s) {
            return r->dispatch(s);
        }};
        if (sink != nullptr) {
            if (typed_h2) {
#if defined(RUVIA_ENABLE_HTTP2)
                cb.http2_frame_ = [sink](const ruvia::http2_frame_record& rec) noexcept {
                    sink->add(rec);
                };
                cb.http2_headers_ = [sink](const ruvia::http2_headers_record& rec) noexcept {
                    sink->add(rec);
                };
#endif
            } else {
                cb.tls_client_hello_ = [sink](const ruvia::tls_client_hello_record& h) noexcept {
                    sink->add(h);
                };
#if defined(RUVIA_ENABLE_HTTP2)
                cb.http2_input_ = [sink](const ruvia::http2_input_record& in) noexcept {
                    sink->add(in);
                };
#endif
#if defined(RUVIA_ENABLE_HTTP3)
                cb.http3_frame_ = [sink](const ruvia::http3_frame_record& f) noexcept {
                    sink->add(f);
                };
                cb.http3_field_ = [sink](const ruvia::http3_field_record& f) noexcept {
                    sink->add(f);
                };
#endif
            }
        }
        return cb;
    },
        {listener});
}

[[nodiscard]] std::uint64_t parse_connection_id(std::string_view text) {
    if (text.empty()) {
        throw std::runtime_error("connection id response is empty");
    }
    return std::stoull(std::string(text));
}

[[nodiscard]] bool well_formed_client_hello(std::string_view msg) {
    if (msg.size() < 4 || static_cast<unsigned char>(msg[0]) != 1) {
        return false;
    }
    const auto len = (std::size_t{static_cast<unsigned char>(msg[1])} << 16) | (std::size_t{static_cast<unsigned char>(msg[2])} << 8) | std::size_t{static_cast<unsigned char>(msg[3])};
    return len == msg.size() - 4;
}

void capture_sent_client_hello(int writing, int, int content_type, const void* bytes, std::size_t size, SSL*, void* arg) {
    if (writing != 0 && content_type == SSL3_RT_HANDSHAKE && size >= 4 && *static_cast<const unsigned char*>(bytes) == SSL3_MT_CLIENT_HELLO) {
        static_cast<std::vector<std::string>*>(arg)->emplace_back(static_cast<const char*>(bytes), size);
    }
}

asio::ssl::stream<asio::ip::tcp::socket> dial_tls(asio::io_context& io, asio::ssl::context& ctx, const asio::ip::tcp::endpoint& ep, std::string_view alpn, const char* groups = nullptr, std::vector<std::string>* hellos = nullptr) {
    ctx.set_verify_mode(asio::ssl::verify_none);
    asio::ssl::stream<asio::ip::tcp::socket> stream(io, ctx);
    if (hellos != nullptr) {
        SSL_set_msg_callback(stream.native_handle(), capture_sent_client_hello);
        SSL_set_msg_callback_arg(stream.native_handle(), hellos);
    }
    if (SSL_set_alpn_protos(stream.native_handle(), reinterpret_cast<const unsigned char*>(alpn.data()), static_cast<unsigned int>(alpn.size())) != 0 || SSL_set_tlsext_host_name(stream.native_handle(), "localhost") != 1 || (groups != nullptr && SSL_set1_groups_list(stream.native_handle(), groups) != 1)) {
        throw std::runtime_error("cannot configure TLS test client");
    }
    stream.next_layer().connect(ep);
    stream.handshake(asio::ssl::stream_base::client);
    return stream;
}

struct tls_exchange final {
    std::uint64_t connection_id_{};
    std::uint16_t client_port_{};
    std::vector<std::string> client_hellos_;
};

tls_exchange https_connection_id(asio::io_context& io, const asio::ip::tcp::endpoint& ep, const char* groups) {
    asio::ssl::context client(asio::ssl::context::tls_client);
    tls_exchange result;
    auto stream = dial_tls(io, client, ep, "\x08http/1.1", groups, &result.client_hellos_);
    result.client_port_ = stream.next_layer().local_endpoint().port();
    asio::write(stream, asio::buffer(std::string_view("GET /id HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")));
    asio::error_code ignored;
    const auto resp = ruvia::test::read_to_end(stream, ignored);
    const auto body = resp.find("\r\n\r\n");
    if (!resp.starts_with("HTTP/1.1 200 ") || body == std::string::npos) {
        throw std::runtime_error("HTTPS connection id request failed");
    }
    result.connection_id_ = parse_connection_id(std::string_view(resp).substr(body + 4));
    return result;
}

#if defined(RUVIA_ENABLE_HTTP2)
std::string http2_opening(std::string_view scheme) {
    std::string block;
    for (const auto& [k, v] : std::array<std::pair<std::string_view, std::string_view>, 4>{{{":method", "GET"}, {":scheme", scheme}, {":authority", "localhost"}, {":path", "/id"}}}) {
        ruvia::test::hpack_encoder::encode_header(block, k, v);
    }
    std::string wire(ruvia::http2_client_preface);
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 1, block);
    return wire;
}

template <typename stream_type>
std::uint64_t read_h2_stream1_id(stream_type& stream) {
    std::string body;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    for (;;) {
        const auto frame = ruvia::test::read_frame(stream, deadline);
        if (frame.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data) && frame.header_.stream_id_ == 1) {
            body += frame.payload_;
            if ((frame.header_.flags_ & 0x1) != 0) {
                return parse_connection_id(body);
            }
        }
    }
}

std::pair<std::uint64_t, std::string> exchange_h2(asio::io_context& io, const asio::ip::tcp::endpoint& ep, bool tls) {
    auto wire = http2_opening(tls ? "https" : "http");
    if (!tls) {
        asio::ip::tcp::socket sock(io);
        sock.connect(ep);
        asio::write(sock, asio::buffer(wire));
        return {read_h2_stream1_id(sock), std::move(wire)};
    }
    asio::ssl::context client(asio::ssl::context::tls_client);
    auto stream = dial_tls(io, client, ep, "\x02h2");
    asio::write(stream, asio::buffer(wire));
    return {read_h2_stream1_id(stream), std::move(wire)};
}

std::string fingerprint_h2_opening(bool reverse, bool empty_initial) {
    std::string wire(ruvia::http2_client_preface);
    if (empty_initial) {
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
    }
    std::string payload;
    for (const auto [id, v] : std::array<std::pair<std::uint16_t, std::uint32_t>, 3>{{{3, 17}, {0xfafa, 101}, {3, 29}}}) {
        const std::array<char, 6> b{static_cast<char>(id >> 8), static_cast<char>(id), static_cast<char>(v >> 24), static_cast<char>(v >> 16), static_cast<char>(v >> 8), static_cast<char>(v)};
        payload.append(b.data(), b.size());
    }
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, payload);
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::priority, 0, 3, std::string_view("\x80\0\0\0\xff", 5));
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::window_update, 0, 0, std::string_view("\0\x70\0\x01", 4));
    std::string block;
    const std::array names = reverse ? std::array{":path", ":authority", ":scheme", ":method"} : std::array{":method", ":scheme", ":authority", ":path"};
    for (const std::string_view name : names) {
        ruvia::test::hpack_encoder::encode_header(block, name, name == ":method" ? "GET" : name == ":scheme" ? "https"
                : name == ":authority"                                                                       ? "localhost"
                                                                                                             : "/id");
    }
    payload.assign(1, '\x02').append("\0\0\0\x03\x29", 5).append(block.data(), 1).append(2, '\0');
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 0x29, 1, payload);
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::continuation, 0, 1, std::string_view(block).substr(1, 2));
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::continuation, 0x4, 1, std::string_view(block).substr(3));
    return wire;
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

TEST(Ruvia, server_observers_see_client_hellos_and_http2_input_by_connection_id) {
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation http_res(io), https_res(io);
    const auto http_ep = http_res.endpoint(), https_ep = https_res.endpoint();
    ruvia::listen_config listener{.address_ = "127.0.0.1", .service_ = ruvia::mixed_http_service{.http_port_ = http_ep.port(), .https_ = {.port_ = https_ep.port(), .tls_ = tls_cfg(identity), .dispatch_ = ruvia::http_dispatch::request_stream}}};
#if defined(RUVIA_ENABLE_HTTP3)
    ruvia::test::udp_port_reservation udp_res(io);
    const auto http3_port = udp_res.endpoint().port();
    std::get<ruvia::mixed_http_service>(listener.service_).https_.transport_ = ruvia::http3_service{.port_ = http3_port};
#endif

    observed_records sink;
    std::set<std::uint64_t> connection_ids;
    {
        auto server = make_observer_group(listener, &sink);
        for (const char* groups : {static_cast<const char*>(nullptr), "brainpoolP256r1tls13:X25519"}) {
            const auto ex = https_connection_id(io, https_ep, groups);
            EXPECT_TRUE(connection_ids.insert(ex.connection_id_).second && ex.client_hellos_.size() == (groups == nullptr ? 1U : 2U));
            const auto hellos = sink.client_hellos(ex.connection_id_);
            ASSERT_EQ(hellos.size(), ex.client_hellos_.size());
            for (std::size_t i = 0; i < hellos.size(); ++i) {
                EXPECT_TRUE(well_formed_client_hello(hellos[i].message_) && hellos[i].message_ == ex.client_hellos_[i] && hellos[i].carrier_ == ruvia::connection_carrier::tcp && !hellos[i].quic_);
                EXPECT_TRUE(hellos[i].endpoints_.local().address().to_string() == "127.0.0.1" && hellos[i].endpoints_.local().port() == https_ep.port() && hellos[i].endpoints_.remote().address().to_string() == "127.0.0.1" && hellos[i].endpoints_.remote().port() == ex.client_port_);
            }
        }
#if defined(RUVIA_ENABLE_HTTP2)
        for (const bool tls : {false, true}) {
            const auto [id, wire] = exchange_h2(io, tls ? https_ep : http_ep, tls);
            EXPECT_TRUE(connection_ids.insert(id).second && sink.http2_input(id).starts_with(ruvia::http2_client_preface) && sink.http2_input(id) == wire);
        }
#endif
#if defined(RUVIA_ENABLE_HTTP3)
        const auto quic_id = http3_connection_id(http3_port, identity);
        EXPECT_TRUE(connection_ids.insert(quic_id).second);
        const auto hellos = sink.client_hellos(quic_id);
        ASSERT_EQ(hellos.size(), 1U);
        EXPECT_TRUE(hellos[0].carrier_ == ruvia::connection_carrier::quic && hellos[0].quic_ && well_formed_client_hello(hellos[0].message_) && hellos[0].endpoints_.local().port() == http3_port && !sink.http3_fingerprint(quic_id).empty());
#endif
    }
    EXPECT_EQ(connection_ids.count(0), 0U);
    const auto before = sink.counts();
    {
        auto quiet = make_observer_group(listener, nullptr);
        EXPECT_NE(https_connection_id(io, https_ep, nullptr).connection_id_, 0U);
#if defined(RUVIA_ENABLE_HTTP2)
        EXPECT_TRUE(exchange_h2(io, http_ep, false).first != 0U && exchange_h2(io, https_ep, true).first != 0U);
#endif
#if defined(RUVIA_ENABLE_HTTP3)
        EXPECT_NE(http3_connection_id(http3_port, identity), 0U);
#endif
    }
    EXPECT_EQ(sink.counts(), before);
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, http2_typed_observers_fingerprint_tls_frames_independently_of_record_boundaries) {
    asio::io_context io;
    ruvia::test::tcp_port_reservation res(io);
    const auto ep = res.endpoint();
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    observed_records sink;
    const ruvia::listen_config listener{.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = ep.port(), .tls_ = tls_cfg(identity), .dispatch_ = ruvia::http_dispatch::request_stream}};
    auto server = make_observer_group(listener, &sink, true);

    for (const bool reverse : {false, true}) {
        for (const bool empty_initial : {false, true}) {
            for (const auto fragment : {std::size_t{1}, std::size_t{7}, std::size_t{4096}}) {
                asio::ssl::context client(asio::ssl::context::tls_client);
                auto stream = dial_tls(io, client, ep, "\x02h2");
                const auto wire = fingerprint_h2_opening(reverse, empty_initial);
                for (std::size_t pos = 0; pos < wire.size(); pos += fragment) {
                    asio::write(stream, asio::buffer(std::string_view(wire).substr(pos, fragment)));
                }
                const auto obs = sink.h2_frames(read_h2_stream1_id(stream));
                const auto off = empty_initial ? 1u : 0u;
                ASSERT_EQ(obs.frames_.size(), off + 6u);
                for (std::size_t i = 0; i < obs.frames_.size(); ++i) {
                    EXPECT_EQ(obs.frames_[i].observation_sequence_, i);
                }
                if (empty_initial) {
                    EXPECT_TRUE(obs.frames_[0].settings().empty());
                }
                const auto& st = obs.frames_[off];
                ASSERT_TRUE(st.settings().size() == 3u && st.settings_complete_ && obs.frames_[off + 1].priority_ && obs.frames_[off + 2].window_increment_ && obs.frames_[off + 3].priority_);
                EXPECT_TRUE(st.settings()[0].value_ == 17u && static_cast<std::uint16_t>(st.settings()[1].id_) == 0xfafa && st.settings()[1].value_ == 101u && st.settings()[2].value_ == 29u);
                EXPECT_TRUE(obs.frames_[off + 1].priority_->weight_ == 256u && obs.frames_[off + 1].priority_->exclusive_ && *obs.frames_[off + 2].window_increment_ == 7340033u && obs.frames_[off + 3].priority_->stream_dependency_ == 3u && obs.frames_[off + 3].priority_->weight_ == 42u);
                EXPECT_TRUE(obs.frames_[off + 4].type_ == ruvia::http2_frame_type::continuation && obs.frames_[off + 5].type_ == ruvia::http2_frame_type::continuation);
                const std::vector<std::string> expected = reverse ? std::vector<std::string>{":path", ":authority", ":scheme", ":method"} : std::vector<std::string>{":method", ":scheme", ":authority", ":path"};
                EXPECT_TRUE(obs.pseudo_names_ == expected && obs.first_frames_ == std::vector<std::uint64_t>(4, off + 3u) && obs.begins_ == 1u && obs.ends_ == 1u);
            }
        }
    }
}
#endif

template <typename address_type>
concept can_format_rate_limit_address_key = requires(address_type&& address, std::span<char, ruvia::rate_limit_key_buffer_bytes> buffer) { ruvia::format_rate_limit_address_key(std::forward<address_type>(address), buffer); };
template <typename string_type>
concept can_record_io_category = requires(ruvia::request_io_metrics& metrics, string_type&& category) { metrics.record(std::forward<string_type>(category), 1); };
template <typename record_type>
concept can_call_rvalue_access_record = requires(record_type&& r) { std::move(r).method(); } || requires(record_type&& r) { std::move(r).path(); } || requires(record_type&& r) { std::move(r).outbound_io(); } || requires(record_type&& r) { std::move(r).route_pattern(); } || requires(record_type&& r) { std::move(r).attributes(); };

static_assert(can_format_rate_limit_address_key<const std::string&> && can_format_rate_limit_address_key<std::string_view> && can_format_rate_limit_address_key<ruvia::ip_address> && !can_format_rate_limit_address_key<std::string>);
static_assert(!std::is_constructible_v<ruvia::native_tls_context_scope, std::string&&, std::uint64_t> && !std::is_constructible_v<ruvia::scoped_request_io_timer, ruvia::request_io_metrics*, std::string&&> && !can_record_io_category<std::string&&> && !can_call_rvalue_access_record<ruvia::access_log_record>);

TEST(Ruvia, standalone_sliding_window_rate_limiter_keys_window_math_and_scopes) {
    using namespace std::chrono;
    std::array<char, ruvia::rate_limit_key_buffer_bytes> buf1{}, buf2{};
    EXPECT_EQ(ruvia::format_rate_limit_address_key("2001:db8:1:2::1", buf1), ruvia::format_rate_limit_address_key("2001:db8:1:2::ffff", buf2));
    const auto v4 = ruvia::format_rate_limit_address_key("192.0.2.9", buf1);
    const std::string unparsed = "local-transport";
    EXPECT_TRUE(v4 == ruvia::format_rate_limit_address_key("::ffff:192.0.2.9", buf2) && v4.data() == buf1.data() && ruvia::format_rate_limit_address_key(unparsed, buf1).data() == unparsed.data());

    ruvia::sliding_window_rate_limiter limiter({.rule_ = {.max_requests_ = 2, .window_ = 10s}, .capacity_per_worker_ = 64});
    const auto t0 = steady_clock::now();
    const auto ip = *ruvia::ip_address::try_parse("203.0.113.5");
    const auto d1 = limiter.decide(ip, t0), d2 = limiter.decide("203.0.113.5", t0), d3 = limiter.decide(ip, t0);
    EXPECT_TRUE(d1.allowed() && d1.limit() == 2U && d1.remaining() == 1U && d2.allowed() && d2.remaining() == 0U && !d3.allowed() && d3.retry_after_seconds() >= 1U);
    ruvia::http_response resp;
    ruvia::apply_rate_limit_headers(resp, d3);
    EXPECT_TRUE(resp.header("Retry-After").has_value() && resp.header("X-RateLimit-Limit") == "2" && resp.header("X-RateLimit-Remaining") == "0");

    // A second policy may have rejected a request admitted by this limiter.
    ruvia::http_response rejected;
    rejected.status(ruvia::http_status::too_many_requests);
    rejected.header("Cache-Control", "public, max-age=60");
    rejected.header("Retry-After", "17");
    ruvia::apply_rate_limit_headers(rejected, d1);
    EXPECT_EQ(rejected.header("Cache-Control"), "no-store");
    EXPECT_EQ(rejected.header("Retry-After"), "17");

    const steady_clock::time_point epoch{}, start{1h};
    const ruvia::rate_limit_rule one_per_sec{.max_requests_ = 1, .window_ = 1s};
    ruvia::sliding_window_rate_limiter local(8);
    for (const auto& [address, equivalent] : {std::pair{"fe80::a%12", "fe80:0:0:0:0:0:0:a%12"}, std::pair{"fe80::b%12", "FE80::B%12"}, std::pair{"fe80::a%13", "FE80::A%13"}, std::pair{"192.0.2.10", "::ffff:192.0.2.10"}, std::pair{"::ffff:192.0.2.10%12", "::ffff:c000:20a%12"}}) {
        EXPECT_TRUE(local.decide(ruvia::ip_address(address), one_per_sec, 1, epoch).allowed()) << address;
        EXPECT_FALSE(local.decide(ruvia::ip_address(equivalent), one_per_sec, 1, epoch).allowed()) << equivalent;
    }
    ruvia::sliding_window_rate_limiter key_lim(8);
    EXPECT_TRUE(key_lim.decide(ruvia::ip_address("fe80::1%4294967295"), one_per_sec, 1, epoch).allowed() && !key_lim.decide("v6s/fe800000000000000000000000000001/4294967295", one_per_sec, 1, epoch).allowed());
    std::string bin_key(64, '\0');
    EXPECT_TRUE(key_lim.decide(bin_key, one_per_sec, 1, epoch).allowed());
    bin_key.back() = 'a';
    EXPECT_TRUE(key_lim.decide(bin_key, one_per_sec, 1, epoch).allowed() && !key_lim.decide(bin_key, one_per_sec, 1, epoch).allowed());

    ruvia::sliding_window_rate_limiter partial({.rule_ = {.max_requests_ = 2, .window_ = 10s}});
    ASSERT_TRUE(partial.decide("reports", start).allowed());
    const auto rec = partial.decide("reports", start + 15s), last_dec = partial.decide("reports", start + 16s);
    EXPECT_TRUE(rec.allowed() && rec.remaining() == 1U && last_dec.allowed() && last_dec.remaining() == 0U && !partial.decide("reports", start + 17s).allowed() && partial.decide("reports", start + 21s).allowed());

    ruvia::sliding_window_rate_limiter red_lim(1);
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(red_lim.decide("key", {.max_requests_ = 4, .window_ = 4s}, 1, epoch).allowed());
    }
    const ruvia::rate_limit_rule reduced{.max_requests_ = 1, .window_ = 4s};
    const auto ref = red_lim.decide("key", reduced, 1, epoch);
    EXPECT_TRUE(!ref.allowed() && ref.retry_after_ms() == 7001U && ref.reset_after_ms() == 8000U && !red_lim.decide("key", reduced, 1, epoch + 7s).allowed() && red_lim.decide("key", reduced, 1, epoch + 7001ms).allowed());

    ruvia::sliding_window_rate_limiter reclaim(1);
    const ruvia::rate_limit_rule short_r{.max_requests_ = 2, .window_ = 1s}, long_r{.max_requests_ = 2, .window_ = 4s};
    EXPECT_TRUE(reclaim.decide("key", short_r, 1, epoch).allowed() && reclaim.decide("key", long_r, 1, epoch).allowed() && !reclaim.decide("other", long_r, 1, epoch + 2s).allowed() && reclaim.decide("other", long_r, 1, epoch + 8s).allowed() && reclaim.decide("other", short_r, 1, epoch + 8s).allowed() && reclaim.decide("key", short_r, 1, epoch + 10s).allowed());

    const auto tmin = (steady_clock::time_point::min)(), tmax = (steady_clock::time_point::max)();
    const auto whole_ms = duration_cast<milliseconds>((steady_clock::duration::max)());
    // Converting whole_ms + 2ms to clock ticks in one step would overflow.
    const auto first_available = tmin + whole_ms + 2ms;
    const ruvia::rate_limit_rule wide{.max_requests_ = 1, .window_ = whole_ms + 1ms};
    ruvia::sliding_window_rate_limiter range_lim(1), wide_lim(1), scoped({.rule_ = {.max_requests_ = 1, .window_ = 10s}, .capacity_per_worker_ = 16});
    EXPECT_TRUE(range_lim.decide("key", {.max_requests_ = 1, .window_ = 1ms}, 1, tmin).allowed() && range_lim.decide("key", {.max_requests_ = 1, .window_ = 1ms}, 1, tmax).allowed());
    ASSERT_TRUE(wide_lim.decide("key", wide, 1, tmin).allowed());
    const auto rej = wide_lim.decide("key", wide, 1, first_available - steady_clock::duration{1});
    EXPECT_FALSE(rej.allowed());
    EXPECT_EQ(rej.retry_after_ms(), 1U);
    EXPECT_TRUE(wide_lim.decide("key", wide, 1, first_available).allowed());
    EXPECT_TRUE(scoped.decide("client-a", t0).allowed() && !scoped.decide("client-a", t0).allowed());
    for (const std::size_t sc : {std::size_t{0}, std::size_t{2}}) {
        EXPECT_TRUE(scoped.decide("client-a", {.max_requests_ = 1, .window_ = 10s}, sc, t0).allowed() && !scoped.decide("client-a", {.max_requests_ = 1, .window_ = 10s}, sc, t0).allowed());
    }
}

TEST(Ruvia, access_log_record_exposes_observability_fields_and_outbound_io_metrics) {
    struct captured_access final {
        std::string method_, path_, route_pattern_;
        ruvia::http_status_code status_{ruvia::http_status::ok};
        std::size_t io_entries_{0}, search_count_{0}, db_count_{0}, missing_count_{99};
        std::vector<std::pair<std::string, std::string>> attributes_;
        ruvia::response_send_progress progress_;
    };
    std::mutex mutex;
    std::vector<captured_access> logs;
    ruvia::test::standalone_server_runner server(
        [](ruvia::router& router) {
        class users_controller final {
        public:
            static void routes(ruvia::routes& r) {
                r.get("/users/:id", &users_controller::user);
                r.get("/metrics", &users_controller::metrics);
            }

        private:
            ruvia::task<ruvia::http_response> user(ruvia::buffered_context& c) {
                c.set_log_attribute("user", c.request().param("id").value_or(""));
                c.set_log_attribute("detail", "initial");
                c.set_log_attribute("detail", std::string(80, 'x'));
                c.set_log_attribute("scope", "users");
                co_return ruvia::response::text("user-" + std::string(c.request().param("id").value_or("")));
            }
            ruvia::task<ruvia::http_response> metrics(ruvia::buffered_context& c) {
                auto* const m = c.worker_services().io_metrics();
                {
                    const ruvia::scoped_request_io_timer t1(m, "search");
                }
                {
                    const ruvia::scoped_request_io_timer t2(m, "search");
                }
                {
                    const ruvia::scoped_request_io_timer t3(m, "db");
                }
                co_return ruvia::response::text("ok");
            }
        };
        router.controller<users_controller>();
    },
        {.callbacks_ = {.access_ = [&](const ruvia::access_log_record& rec) noexcept {
        try {
            captured_access e{std::string(rec.method()), std::string(rec.path()), std::string(rec.route_pattern()), rec.status(), rec.outbound_io().size(), rec.outbound_io("search").count_, rec.outbound_io("db").count_, rec.outbound_io("missing").count_, {}, rec.send_progress()};
            for (const auto& a : rec.attributes()) {
                e.attributes_.emplace_back(std::string(a.key_), std::string(a.value_));
            }
            std::lock_guard lock(mutex);
            logs.push_back(std::move(e));
        } catch (...) {
        }
    }}});

    asio::io_context io;
    const auto user_resp = ruvia::test::exchange(io, server.endpoint(), "GET /users/42 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    const auto metrics_resp = ruvia::test::exchange(io, server.endpoint(), "GET /metrics HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(user_resp.starts_with("HTTP/1.1 200") && user_resp.ends_with("user-42") && metrics_resp.starts_with("HTTP/1.1 200"));
    server.shutdown();

    std::lock_guard lock(mutex);
    ASSERT_EQ(logs.size(), 2U);
    EXPECT_TRUE(logs[0].method_ == "GET" && logs[0].path_ == "/users/42" && logs[0].status_ == ruvia::http_status::ok && (logs[0].route_pattern_.empty() || logs[0].route_pattern_ == "/users/:id"));
    const auto& sent = logs[0].progress_;
    EXPECT_TRUE(sent.state_ == ruvia::response_send_state::completed && sent.expected_body_bytes_ == 7 && sent.body_bytes_ == 7 && sent.first_body_micros_ && *sent.first_body_micros_ <= sent.prepare_micros_ + sent.send_micros_);
    EXPECT_EQ(logs[1].progress_.body_bytes_, 2U);
    const std::vector<std::pair<std::string, std::string>> expected_attributes{{"user", "42"}, {"detail", std::string(80, 'x')}, {"scope", "users"}};
    EXPECT_EQ(logs[0].attributes_, expected_attributes);
    EXPECT_TRUE(logs[1].attributes_.empty());
    EXPECT_TRUE(logs[1].io_entries_ == 2U && logs[1].search_count_ == 2U && logs[1].db_count_ == 1U && logs[1].missing_count_ == 0U);
}

}  // namespace server_observation_test
