#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <list>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>
#include <asio/redirect_error.hpp>
#include <asio/use_awaitable.hpp>
#include <gtest/gtest.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>

#include "http3_test_client.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/http3_connection.h"
#include "ruvia/http_client.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_response.h"
#include "ruvia/http_server.h"
#include "ruvia/operation_options.h"
#include "ruvia/router.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/websocket.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "transport/quic/http3_quic_connection.h"
#include "transport/quic/http3_quic_tls.h"
#include "transport/quic/quic_connection_id.h"
#include "web/http/quic_fixture.h"
#include "worker_task_fixture.h"

namespace http3_quic_test {
using ruvia::http_client_test::unwrap_client;
using namespace std::chrono_literals;

template <typename T>
concept can_borrow_http3_codec = requires(T&& c) { std::forward<T>(c).http3(); };
template <typename bytes_type>
constexpr bool can_decode_quic_initial = requires(bytes_type&& b) { ruvia::decode_quic_initial_packet(std::forward<bytes_type>(b)); };
static_assert(can_decode_quic_initial<ruvia::byte_view> && can_decode_quic_initial<std::vector<std::byte>&> && can_decode_quic_initial<const std::array<std::byte, 1200>&>);
static_assert(!can_decode_quic_initial<std::vector<std::byte>> && !can_decode_quic_initial<const std::vector<std::byte>> && !can_decode_quic_initial<std::initializer_list<std::byte>>);
template <typename T>
concept can_borrow_quic_native = requires(T&& c) { std::forward<T>(c).native(); };

static_assert(!can_borrow_http3_codec<ruvia::http3_quic_connection> && !can_borrow_http3_codec<const ruvia::http3_quic_connection>);
static_assert(!can_borrow_quic_native<ruvia::http3_quic_connection> && !can_borrow_quic_native<const ruvia::http3_quic_connection>);

constexpr auto stateless_reset_secret = [] {
    ruvia::quic_endpoint_secret secret{};
    std::ranges::transform(std::string_view("Ruvia-h3-test-reset-secret-01234"), secret.begin(), [](char c) {
        return static_cast<std::byte>(c);
    });
    return secret;
}();

[[nodiscard]] const ruvia::test::tls_identity& shared_identity() {
    static const ruvia::test::tls_identity identity("localhost", "DNS:localhost,DNS:a.localhost,DNS:b.localhost,DNS:c.localhost");
    return identity;
}

[[nodiscard]] ruvia::ip_endpoint loopback_endpoint(std::uint16_t port) {
    return {ruvia::ip_address::ipv4({127, 0, 0, 1}), ruvia::port_number{port}};
}

struct quic_pair_options final {
    std::uint64_t max_request_streams_{ruvia::http3_quic_transport_options{}.initial_max_streams_bidi_};
    std::size_t max_pending_datagram_bytes_{ruvia::http3_quic_transport_options{}.max_pending_datagram_bytes_};
    ruvia::http3_server_options http3_{};
    std::uint32_t version_{ruvia::quic_version_v1};
    std::size_t client_max_udp_payload_size_{ruvia::http3_quic_transport_options{}.max_udp_payload_size_};
    std::optional<std::uint64_t> server_max_datagram_frame_size_{};
    std::optional<std::uint64_t> server_max_udp_payload_size_{};
};

[[nodiscard]] ruvia::http3_quic_server_options accept_initial(ruvia::byte_view packet, const ruvia::http3_quic_path& path, ruvia::quic_timestamp now, const quic_pair_options& opts) {
    const auto initial = ruvia::decode_quic_initial_packet(packet);
    if (!initial) {
        throw std::invalid_argument("invalid QUIC Initial");
    }
    const auto scid = ruvia::test::http3_test_random_connection_id(16);
    return {
        .transport_ = {
            .configure_crypto_callbacks_ = ruvia::install_http3_quic_server_crypto_callbacks,
            .owner_callbacks_ = {.get_new_connection_id_ = ruvia::test::http3_test_new_connection_id},
            .source_connection_id_ = scid,
            .destination_connection_id_ = ruvia::quic_cid(initial->scid_),
            .initial_path_ = path,
            .version_ = initial->version_,
            .initial_timestamp_ = now,
            .initial_max_streams_bidi_ = opts.max_request_streams_,
            .max_pending_datagram_bytes_ = opts.max_pending_datagram_bytes_,
        },
        .original_destination_connection_id_ = ruvia::quic_cid(initial->dcid_),
        .stateless_reset_token_ = ruvia::make_quic_stateless_reset_token(stateless_reset_secret, scid.bytes()).value(),
        .disable_active_migration_ = true,
        .http3_ = opts.http3_,
    };
}

void drain_events(ruvia::http3_quic_connection& conn, std::list<ruvia::http3_event>& events) {
    while (auto e = conn.next_event()) {
        events.push_back(std::move(*e));
    }
}

class in_memory_h3_pair final {
public:
    explicit in_memory_h3_pair(ruvia::test::tls_identity& identity, const quic_pair_options& opts = {}, const ruvia::test::http3_test_resumption* ticket = nullptr) :
        client_path_{loopback_endpoint(50000), loopback_endpoint(443)},
        server_path_{loopback_endpoint(443), loopback_endpoint(50000)},
        client_initial_dcid_(ruvia::test::http3_test_random_connection_id(18)),
        client_tls_(identity.ca_file_, "localhost", ticket, ticket && ticket->permits_early_data()),
        server_tls_(ruvia::http3_quic_tls_session::server(*identity.context_.native_handle())) {
        client_.emplace(ruvia::http3_quic_connection::client({
            .transport_ = {
                .configure_crypto_callbacks_ = ruvia::install_http3_quic_client_crypto_callbacks,
                .owner_callbacks_ = {.get_new_connection_id_ = ruvia::test::http3_test_new_connection_id},
                .source_connection_id_ = ruvia::test::http3_test_random_connection_id(16),
                .destination_connection_id_ = client_initial_dcid_,
                .initial_path_ = client_path_,
                .version_ = opts.version_,
                .initial_timestamp_ = now_,
                .max_udp_payload_size_ = opts.client_max_udp_payload_size_,
                .max_pending_datagram_bytes_ = opts.max_pending_datagram_bytes_,
            },
            .http3_ = {.settings_ = {.enable_h3_datagram_ = opts.http3_.settings_.enable_h3_datagram_}},
        }));
        client_tls_.bind(*client_);
        if (ticket && ticket->permits_early_data() && client_->start_early_http3(ticket->transport_parameters_, ticket->settings_) != ruvia::http3_quic_status::accepted) {
            throw std::runtime_error("failed to restore early HTTP/3 settings");
        }
        std::array<std::byte, 2048> buf{};
        const auto init = client_->next_datagram(buf, now_);
        initial_bytes_ = init.written_bytes_;
        drain_events(*client_, client_events_);
        const std::span<const std::byte> bytes(buf.data(), init.written_bytes_);
        const auto server_options = accept_initial(bytes, server_path_, now_, opts);
        server_reset_token_ = *server_options.stateless_reset_token_;
        server_.emplace(ruvia::http3_quic_connection::server(server_options));
        if (opts.server_max_datagram_frame_size_ || opts.server_max_udp_payload_size_) {
            auto* native = server_->native();
            auto params = *ngtcp2_conn_get_local_transport_params2(native);
            params.max_datagram_frame_size = opts.server_max_datagram_frame_size_.value_or(params.max_datagram_frame_size);
            params.max_udp_payload_size = opts.server_max_udp_payload_size_.value_or(params.max_udp_payload_size);
            if (ngtcp2_conn_set_local_transport_params(native, &params) != 0) {
                throw std::runtime_error("failed to set server datagram limits");
            }
        }
        server_tls_.bind(*server_);
        (void)server_->receive_datagram(server_path_, init.ecn_, bytes, now_);
        drain_events(*server_, server_events_);
    }

    void exchange() {
        for (int round = 0; round < 256; ++round) {
            now_ += NGTCP2_MILLISECONDS;
            if (relay(*client_, client_events_, *server_, server_path_, server_events_) + relay(*server_, server_events_, *client_, client_path_, client_events_) == 0) {
                return;
            }
        }
        throw std::runtime_error("in-memory QUIC exchange did not settle");
    }

    void start_h3() {
        exchange();
        ASSERT_TRUE(client_->start_http3() == ruvia::http3_quic_status::accepted && server_->start_http3() == ruvia::http3_quic_status::accepted);
        exchange();
    }

    [[nodiscard]] bool server_h3_selected() const noexcept {
        const unsigned char* proto = nullptr;
        unsigned int len = 0;
        SSL_get0_alpn_selected(&server_tls_.native(), &proto, &len);
        return std::string_view(reinterpret_cast<const char*>(proto), len) == "h3";
    }

    ruvia::http3_quic_path client_path_, server_path_;
    ruvia::quic_timestamp now_{NGTCP2_SECONDS};
    ruvia::quic_cid client_initial_dcid_;
    ruvia::http3_quic_stateless_reset_token server_reset_token_{};
    ruvia::test::http3_test_client_tls client_tls_;
    ruvia::http3_quic_tls_session server_tls_;
    std::optional<ruvia::http3_quic_connection> client_, server_;
    std::list<ruvia::http3_event> client_events_{}, server_events_{};
    std::size_t initial_bytes_{0};

private:
    std::size_t relay(ruvia::http3_quic_connection& from, std::list<ruvia::http3_event>& fe, ruvia::http3_quic_connection& to, const ruvia::http3_quic_path& tp, std::list<ruvia::http3_event>& te) {
        std::size_t moved = 0;
        std::array<std::byte, 2048> buf{};
        for (;;) {
            const auto w = from.next_datagram(buf, now_);
            drain_events(from, fe);
            if (w.status_ != ruvia::http3_quic_status::accepted || w.written_bytes_ == 0) {
                return moved;
            }
            ++moved;
            (void)to.receive_datagram(tp, w.ecn_, std::span<const std::byte>(buf.data(), w.written_bytes_), now_);
            drain_events(to, te);
        }
    }
};

std::atomic<std::size_t> unsafe_requests{0}, early_retries{0};

ruvia::http_response make_route_response(ruvia::buffered_context& c) {
    const auto* tls = c.transport().connection().tls();
    std::string out(tls ? tls->server_name() : std::string_view());
    out.append("|").append(c.request().authority()).append("|").append(std::to_string(c.transport().connection().connection_id())).append("|").append(c.transport().early_data() ? "early" : "one-rtt");
    auto resp = ruvia::response::text(std::move(out));
    if (const auto alt = c.request().header("alt-used")) {
        resp.header("x-received-alt-used", *alt);
    }
    if (const auto adv = c.request().header("x-advertise-alternative")) {
        resp.header("alt-svc", *adv);
    }
    return resp;
}

class resumption_controller final {
public:
    static void routes(ruvia::routes& routes) {
        routes.get("/resumption/safe", &resumption_controller::safe);
        routes.post("/resumption/unsafe", &resumption_controller::unsafe);
        routes.get("/resumption/worker", &resumption_controller::worker);
        routes.get("/resumption/gzip", &resumption_controller::gzip);
        routes.get("/resumption/retry", &resumption_controller::retry);
        routes.get("/resumption/body", &resumption_controller::body);
        routes.get("/resumption/advertise", &resumption_controller::advertise);
        routes.get("/resumption/reprioritize", &resumption_controller::reprioritize);
        routes.get("/resumption/route", &resumption_controller::route);
        routes.get("/resumption/misdirected", &resumption_controller::misdirected);
        routes.post("/resumption/route", &resumption_controller::post_route);
    }

private:
    ruvia::task<ruvia::http_response> safe(ruvia::buffered_context& c) {
        co_return ruvia::response::text(c.transport().early_data() ? "early" : "one-rtt");
    }
    ruvia::task<ruvia::http_response> unsafe(ruvia::buffered_context& c) {
        ++unsafe_requests;
        co_return ruvia::response::text(c.transport().early_data() ? "unsafe-early" : "unsafe-one-rtt");
    }
    ruvia::task<ruvia::http_response> worker(ruvia::buffered_context& c) {
        co_return ruvia::response::text(std::to_string(c.worker().id()));
    }
    ruvia::task<ruvia::http_response> gzip(ruvia::buffered_context&) {
        const std::array hdr{ruvia::http_header_view{"content-encoding", "gzip"}};
        co_return ruvia::response::text(ruvia::encode_http_content(ruvia::http_content_coding::gzip, std::string(128, 'a')).value(), {.headers_ = hdr});
    }
    ruvia::task<ruvia::http_response> retry(ruvia::buffered_context& c) {
        if (c.transport().early_data()) {
            ++early_retries;
            if (c.request().query("slow").has_value()) {
                (void)co_await ruvia::sleep_for(c.worker(), 300ms, c.stop_token());
            }
            co_return ruvia::response::text("retry", {.status_ = ruvia::http_status::too_early});
        }
        co_return ruvia::response::text("retried");
    }
    ruvia::task<ruvia::http_response> body(ruvia::buffered_context& c) {
        const auto bytes = co_await c.body().read_text();
        co_return ruvia::response::text(std::string(c.transport().early_data() ? "early:" : "one-rtt:").append(bytes));
    }
    ruvia::task<ruvia::http_response> advertise(ruvia::buffered_context& c) {
        constexpr std::array<std::string_view, 2> origins{"https://localhost:8443", "https://api.localhost:8443"};
        EXPECT_TRUE(c.transport().advertise_origins(origins));
        const auto pri = c.request().priority();
        co_return ruvia::response::text("u=" + std::to_string(pri.urgency_.value()) + ",i=" + (pri.incremental_ ? "1" : "0"), {.priority_ = ruvia::http_priority_fields{.urgency_ = ruvia::http_priority_urgency(2), .incremental_ = true}});
    }
    ruvia::task<void> reprioritize(ruvia::stream_context& c) {
        auto s = co_await c.response().stream_text().commit();
        if (!s) {
            co_return;
        }
        const auto init = c.request().priority();
        co_await s->write("u=" + std::to_string(init.urgency_.value()) + ",i=" + (init.incremental_ ? "1" : "0") + "\n");
        for (int p = 0; p < 50 && !(c.request().priority().urgency_.value() == 1 && c.request().priority().incremental_); ++p) {
            (void)co_await ruvia::sleep_for(c.worker(), 10ms, c.stop_token());
        }
        const auto upd = c.request().priority();
        co_await s->write("u=" + std::to_string(upd.urgency_.value()) + ",i=" + (upd.incremental_ ? "1" : "0"));
        co_await std::move(*s).finish();
    }
    ruvia::task<ruvia::http_response> route(ruvia::buffered_context& c) {
        co_return make_route_response(c);
    }
    ruvia::task<ruvia::http_response> misdirected(ruvia::buffered_context& c) {
        auto response = make_route_response(c);
        response.status(ruvia::http_status::misdirected_request);
        co_return response;
    }
    ruvia::task<ruvia::http_response> post_route(ruvia::buffered_context& c) {
        (void)co_await c.body().read_text();
        co_return make_route_response(c);
    }
};

// Isolated 4-worker http_server_group with 3 independently keyed H3 listeners. Zero ruvia::app().
class h3_group_server final {
public:
    h3_group_server() :
        enabled_tcp_(io_),
        disabled_tcp_(io_),
        retry_tcp_(io_),
        enabled_udp_(io_),
        disabled_udp_(io_),
        retry_udp_(io_),
        base_url_("https://localhost:" + std::to_string(enabled_udp_.endpoint().port())),
        retry_base_url_("https://localhost:" + std::to_string(retry_udp_.endpoint().port())),
        pool_({.worker_count_ = 4}) {
        pool_.start();
        std::vector<ruvia::worker_ref> loops;
        for (std::size_t i = 0; i < 4; ++i) {
            loops.push_back(pool_.worker(i));
        }
        group_.emplace(loops, [](const ruvia::worker_ref& w) -> ruvia::http_server_callbacks {
            auto r = std::make_shared<ruvia::router>(w);
            r->controller<resumption_controller>();
            r->freeze();
            return {.request_stream_ = [r = std::move(r)](ruvia::request_stream& s) {
                return r->dispatch(s);
            }};
        });
        const auto& id = shared_identity();
        const auto tls = [&id] {
            return ruvia::server_tls_config{.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = id.ca_file_, .private_key_file_ = id.private_key_file()}}}}};
        };
        group_->set_listeners({
            {.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = enabled_tcp_.endpoint().port(), .tls_ = tls(), .dispatch_ = ruvia::http_dispatch::request_stream, .transport_ = ruvia::http3_service{.port_ = enabled_udp_.endpoint().port(), .early_data_ = true}}},
            {.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = disabled_tcp_.endpoint().port(), .tls_ = tls(), .dispatch_ = ruvia::http_dispatch::request_stream, .transport_ = ruvia::http3_service{.port_ = disabled_udp_.endpoint().port()}}},
            {.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = retry_tcp_.endpoint().port(), .tls_ = tls(), .dispatch_ = ruvia::http_dispatch::request_stream, .transport_ = ruvia::http3_service{.port_ = retry_udp_.endpoint().port(), .retry_ = true}}},
        });
        auto loop = pool_.worker(0);
        loop.submit(group_->start(loop)).take_value().take_value();
    }
    ~h3_group_server() {
        if (group_) {
            try {
                auto loop = pool_.worker(0);
                loop.submit(group_->shutdown(loop)).take_value().take_value();
            } catch (...) {
            }
            group_.reset();
        }
        pool_.request_stop();
        pool_.join();
    }

    [[nodiscard]] ruvia::test::http3_test_client connect(bool enabled = true, const ruvia::test::http3_test_resumption* t = nullptr, bool early = false) const {
        return ruvia::test::http3_test_client(enabled ? enabled_udp_.endpoint() : disabled_udp_.endpoint(), shared_identity().ca_file_, "localhost", 5s, t, early);
    }
    [[nodiscard]] ruvia::test::http3_test_client connect_retry() const {
        return ruvia::test::http3_test_client(retry_udp_.endpoint(), shared_identity().ca_file_, "localhost", 5s);
    }
    [[nodiscard]] asio::ip::udp::endpoint retry_endpoint() const noexcept {
        return retry_udp_.endpoint();
    }
    [[nodiscard]] std::uint16_t enabled_tcp_port() const noexcept {
        return enabled_tcp_.endpoint().port();
    }
    [[nodiscard]] asio::ip::udp::endpoint enabled_endpoint() const noexcept {
        return enabled_udp_.endpoint();
    }
    [[nodiscard]] asio::ip::udp::endpoint disabled_endpoint() const noexcept {
        return disabled_udp_.endpoint();
    }
    [[nodiscard]] ruvia::http_client_config outbound_config(bool early = true) const {
        ruvia::http_client_config cfg{.base_url_ = base_url_, .idle_timeout_ = 100ms, .versions_ = {.http1_ = false, .http2_ = false, .http3_ = true}};
        cfg.http3_.enable_early_data_ = early;
        cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = shared_identity().ca_file_};
        return cfg;
    }
    [[nodiscard]] ruvia::http_client_config retry_outbound_config() const {
        auto cfg = outbound_config(false);
        cfg.base_url_ = retry_base_url_;
        return cfg;
    }
    [[nodiscard]] static h3_group_server& shared() {
        static h3_group_server instance;
        return instance;
    }

private:
    asio::io_context io_;
    ruvia::test::tcp_port_reservation enabled_tcp_, disabled_tcp_, retry_tcp_;
    ruvia::test::udp_port_reservation enabled_udp_, disabled_udp_, retry_udp_;
    std::string base_url_, retry_base_url_;
    ruvia::worker_pool pool_;
    std::optional<ruvia::http_server_group> group_;
};

ruvia::task<std::string> read_text(ruvia::http_client_response& resp) {
    auto b = unwrap_client(co_await resp.bytes());
    co_return std::string(b.text());
}

ruvia::task<std::string> get_text(ruvia::http_executor c, std::string_view p) {
    auto r = unwrap_client(co_await c.get(p).send());
    EXPECT_TRUE(r.ok());
    co_return co_await read_text(r);
}

template <typename fn_type>
void run_on_pool(std::size_t count, fn_type&& fn) {
    ruvia::blocking_pool blocking;
    ruvia::worker_pool loops({.worker_count_ = count, .blocking_pool_ = &blocking});
    loops.start();
    std::exception_ptr err;
    try {
        std::vector<ruvia::root_task<void>> futures;
        for (std::size_t i = 0; i < count; ++i) {
            auto l = loops.worker(i);
            futures.push_back(l.submit(fn(l)).take_value());
        }
        for (auto& f : futures) {
            std::move(f).take_value();
        }
    } catch (...) {
        err = std::current_exception();
    }
    loops.request_stop();
    loops.join();
    if (err) {
        std::rethrow_exception(err);
    }
}

template <typename fn_type>
ruvia::task<void> with_client(ruvia::worker_ref loop, const ruvia::http_client_config& cfg, fn_type&& fn) {
    ruvia::http_client owner(loop, cfg);
    std::exception_ptr err;
    try {
        co_await fn(owner);
    } catch (...) {
        err = std::current_exception();
    }
    co_await owner.shutdown();
    if (err) {
        std::rethrow_exception(err);
    }
}

ruvia::test::http3_test_resumption capture_ticket(bool enabled = true) {
    auto client = h3_group_server::shared().connect(enabled);
    EXPECT_EQ(client.request("GET", "/resumption/safe").body_, "one-rtt");
    return client.capture_resumption();
}

class migration_relay final {
public:
    migration_relay(const ruvia::worker_ref& loop, asio::ip::udp::endpoint server) :
        sock_(ruvia::asio_context(loop), {asio::ip::address_v4::loopback(), 0}),
        server_(server),
        done_(loop) {
        asio::co_spawn(ruvia::asio_executor(loop), serve(), [this](std::exception_ptr) {
            done_flag_ = true;
            done_.notify();
        });
    }
    [[nodiscard]] std::uint16_t port() const {
        return sock_.local_endpoint().port();
    }
    void block() noexcept {
        blocked_ = true;
    }
    void redirect(asio::ip::udp::endpoint server) noexcept {
        previous_server_ = std::exchange(server_, server);
    }
    [[nodiscard]] ruvia::task<void> shutdown() {
        std::error_code ec;
        sock_.close(ec);
        while (!done_flag_) {
            co_await done_.wait();
        }
    }

private:
    asio::awaitable<void> serve() {
        std::array<std::byte, 65536> buf;
        for (;;) {
            asio::ip::udp::endpoint sender;
            std::error_code ec;
            const auto n = co_await sock_.async_receive_from(asio::buffer(buf), sender, asio::redirect_error(asio::use_awaitable, ec));
            if (ec) {
                co_return;
            }
            if (!blocked_ && sender != previous_server_) {
                if (sender != server_) {
                    client_ = sender;
                }
                co_await sock_.async_send_to(asio::buffer(buf.data(), n), sender == server_ ? client_ : server_, asio::redirect_error(asio::use_awaitable, ec));
                if (ec) {
                    co_return;
                }
            }
        }
    }
    asio::ip::udp::socket sock_;
    asio::ip::udp::endpoint server_, previous_server_, client_;
    ruvia::worker_signal done_;
    bool blocked_{}, done_flag_{};
};

struct route_obs final {
    std::string sni_, auth_;
    bool early_{false}, reused_{false};
    std::uint64_t conn_{};
};

ruvia::task<route_obs> observe_route(ruvia::http_executor c, ruvia::http_client_request_options opts) {
    auto r = unwrap_client(co_await c.get("/resumption/route").configure(std::move(opts)).send());
    EXPECT_TRUE(r.ok() && r.protocol_version() == ruvia::http_protocol_version::http3);
    const auto t = co_await read_text(r);
    const auto p1 = t.find('|'), p2 = t.find('|', p1 + 1), p3 = t.find('|', p2 + 1);
    co_return route_obs{t.substr(0, p1), t.substr(p1 + 1, p2 - p1 - 1), t.substr(p3 + 1) == "early", r.connection_info().reused_, r.connection_info().id_};
}

[[nodiscard]] ruvia::http_client_request_options route_options(std::string_view auth, std::optional<std::string_view> sni = std::nullopt, std::optional<std::string_view> dial = std::nullopt) {
    ruvia::http_client_request_options o;
    o.authority_.emplace(auth);
    if (sni) {
        o.server_name_.emplace(*sni);
    }
    if (dial) {
        o.dial_host_.emplace(*dial);
    }
    return o;
}

TEST(Ruvia, http3_tickets_follow_wire_settings_and_transport_not_local_output_limits) {
    ruvia::test::tls_identity id("localhost");
    ruvia::configure_http3_server_tls_context(*id.context_.native_handle());
    in_memory_h3_pair first(id, {.max_request_streams_ = 7, .http3_ = {.enable_connect_protocol_ = true}});
    first.start_h3();
    const auto settings = first.client_->http3().peer_settings();
    ASSERT_TRUE(first.client_tls_.has_ticket() && settings);
    const ruvia::test::http3_test_resumption ticket{.session_ = first.client_tls_.ticket(), .settings_ = *settings};
    const auto check_resumption = [&](const quic_pair_options& options, bool expected) {
        in_memory_h3_pair next(id, options, &ticket);
        next.start_h3();
        ASSERT_TRUE(next.client_->handshake_completed() && next.server_->handshake_completed());
        EXPECT_EQ(next.client_tls_.resumed(), expected);
    };
    check_resumption({.max_request_streams_ = 7, .http3_ = {.settings_ = {.max_stream_output_bytes_ = 4096}, .enable_connect_protocol_ = true}}, true);
    check_resumption({.max_request_streams_ = 7, .http3_ = {.enable_connect_protocol_ = false}}, false);
    check_resumption({.max_request_streams_ = 7, .http3_ = {.settings_ = {.qpack_blocked_streams_ = 1}, .enable_connect_protocol_ = true}}, false);
    check_resumption({.max_request_streams_ = 6, .http3_ = {.enable_connect_protocol_ = true}}, false);
    check_resumption({.max_request_streams_ = 7, .http3_ = {.enable_connect_protocol_ = true}, .version_ = ruvia::quic_version_v2}, false);
}

TEST(Ruvia, http3_early_qpack_capacity_must_repeat_a_nonzero_remembered_value) {
    ruvia::test::tls_identity id("localhost");
    ruvia::configure_http3_server_tls_context(*id.context_.native_handle(), ruvia::http3_quic_early_data::enabled);
    for (const auto remembered : {0U, 32U}) {
        SCOPED_TRACE(remembered);
        const quic_pair_options options{.http3_ = {.settings_ = {.max_field_section_size_ = 4096, .qpack_max_dtable_capacity_ = remembered, .qpack_blocked_streams_ = 0, .enable_h3_datagram_ = false}, .enable_connect_protocol_ = false}};
        in_memory_h3_pair first(id, options);
        first.start_h3();
        const auto settings = first.client_->http3().peer_settings();
        ASSERT_TRUE(first.client_tls_.has_ticket() && settings);
        ASSERT_EQ(settings->qpack_max_dtable_capacity_, remembered);
        ruvia::test::http3_test_resumption ticket{.session_ = first.client_tls_.ticket(), .transport_parameters_ = std::vector<std::byte>(256), .settings_ = *settings};
        const auto size = first.client_->encode_early_transport_parameters(ticket.transport_parameters_);
        ASSERT_TRUE(size);
        ticket.transport_parameters_.resize(*size);

        const auto check = [&](std::optional<std::uint8_t> current, bool compatible) {
            SCOPED_TRACE(current ? static_cast<int>(*current) : -1);
            // Keep the ticket context unchanged so TLS accepts early data.
            // Send a control stream directly: SETTINGS with the same field
            // limit (4096), followed by the current capacity unless omitted.
            const std::array<std::uint8_t, 8> control{0, 4, static_cast<std::uint8_t>(current ? 5 : 3), 6, 0x50, 0, 1, current.value_or(0)};
            const auto length = current ? control.size() : control.size() - 2;
            in_memory_h3_pair next(id, options, &ticket);
            next.exchange();
            ASSERT_EQ(next.client_tls_.early_data_status(), SSL_EARLY_DATA_ACCEPTED);
            auto* server = next.server_->native();
            std::int64_t stream_id = -1;
            ASSERT_EQ(ngtcp2_conn_open_uni_stream(server, &stream_id, nullptr), 0);
            std::array<std::uint8_t, 1350> packet{};
            ngtcp2_ssize consumed = 0;
            const auto written = ngtcp2_conn_write_stream(server, nullptr, nullptr, packet.data(), packet.size(), &consumed, NGTCP2_WRITE_STREAM_FLAG_NONE, stream_id, control.data(), length, next.now_);
            ASSERT_GT(written, 0);
            ASSERT_EQ(consumed, static_cast<ngtcp2_ssize>(length));
            const auto result = next.client_->receive_datagram(next.client_path_, 0, std::as_bytes(std::span(packet).first(static_cast<std::size_t>(written))), next.now_);
            const auto received = next.client_->http3().peer_settings();
            if (compatible) {
                ASSERT_EQ(result.status_, ruvia::http3_quic_status::accepted);
                ASSERT_TRUE(received);
                EXPECT_EQ(received->qpack_max_dtable_capacity_, current.value_or(0));
            } else {
                EXPECT_EQ(result.application_error_code_, ruvia::http3_error_code::qpack_decoder_stream_error);
                EXPECT_FALSE(received);
            }
        };
        if (remembered == 0) {
            check(std::nullopt, true);
            check(32, true);
        } else {
            check(std::nullopt, false);
            check(0, false);
            check(31, false);
            check(32, true);
            check(33, false);
        }
    }
}

TEST(Ruvia, http3_quic_initial_output_and_retry_connection_ids) {
    using connection = ruvia::http3_quic_connection;
    const ruvia::http3_quic_path path{ruvia::ip_endpoint("[fe80::1%3]:50000"), ruvia::ip_endpoint("[fe80::2%3]:443")};
    ruvia::http3_quic_client_options options{
        .transport_ = {
            .configure_crypto_callbacks_ = ruvia::install_http3_quic_client_crypto_callbacks,
            .owner_callbacks_ = {.get_new_connection_id_ = ruvia::test::http3_test_new_connection_id},
            .source_connection_id_ = ruvia::quic_cid(ruvia::as_bytes("client01")),
            .destination_connection_id_ = ruvia::quic_cid(ruvia::as_bytes("initial1")),
            .initial_path_ = path,
            .version_ = 0,
            .initial_timestamp_ = NGTCP2_SECONDS,
            .idle_timeout_ = 1ns,
        },
    };
    EXPECT_THROW((void)connection::client(options), std::invalid_argument);
    options.transport_.version_ = ruvia::quic_version_v1;
    ruvia::test::http3_test_client_tls tls(shared_identity().ca_file_, "localhost");
    auto client = connection::client(options);
    tls.bind(client);
    EXPECT_EQ(ngtcp2_conn_get_local_transport_params2(client.native())->max_idle_timeout, NGTCP2_MILLISECONDS);

    std::array<std::byte, 1200> buffer{};
    EXPECT_EQ(client.next_datagram(std::span(buffer).first(1199), NGTCP2_SECONDS).status_, ruvia::http3_quic_status::invalid_state);
    const auto initial = client.next_datagram(buffer, NGTCP2_SECONDS);
    ASSERT_EQ(initial.status_, ruvia::http3_quic_status::accepted);
    ASSERT_EQ(initial.written_bytes_, buffer.size());
    EXPECT_EQ(initial.path_, path);
    auto server = accept_initial(buffer, {path.remote_, path.local_}, NGTCP2_SECONDS, {});
    ASSERT_EQ(server.original_destination_connection_id_, options.transport_.destination_connection_id_);
    server.transport_.version_ = 0x1a2a3a4a;
    EXPECT_THROW((void)connection::server(server), std::invalid_argument);
    server.transport_.version_ = ruvia::quic_version_v1;
    server.original_destination_connection_id_ = ruvia::quic_cid(ruvia::as_bytes("short"));
    EXPECT_THROW((void)connection::server(server), std::invalid_argument);
    server.original_destination_connection_id_ = options.transport_.destination_connection_id_;
    server.retry_token_ = ruvia::as_bytes("token");
    server.retry_source_connection_id_ = server.original_destination_connection_id_;
    EXPECT_THROW((void)connection::server(server), std::invalid_argument);
    server.retry_source_connection_id_ = ruvia::quic_cid(ruvia::as_bytes("retry"));
    auto retried = connection::server(server);
    const auto* params = ngtcp2_conn_get_local_transport_params2(retried.native());
    ASSERT_TRUE(params->retry_scid_present && params->original_dcid_present);
    EXPECT_EQ(params->retry_scid.datalen, 5U);
    EXPECT_EQ(params->original_dcid.datalen, 8U);
}

TEST(Ruvia, http3_quic_engine_handshake_datagrams_credit_and_stateless_reset) {
    using status = ruvia::http3_quic_status;
    ruvia::test::tls_identity id("localhost");
    ruvia::configure_http3_server_tls_context(*id.context_.native_handle(), ruvia::http3_quic_early_data::disabled);
    // 1. In-memory TLS 1.3 handshake, ALPN h3, transport params, early-params restore, and stateless reset bounds.
    {
        in_memory_h3_pair pair(id);
        std::array<std::byte, 512> pbuf{};
        EXPECT_TRUE(pair.initial_bytes_ >= 1200U && !pair.client_->handshake_completed() && !pair.client_->encode_early_transport_parameters(pbuf));
        pair.start_h3();
        EXPECT_TRUE(pair.client_->handshake_completed() && pair.server_->handshake_completed() && pair.client_tls_.verify_result() == X509_V_OK && pair.client_tls_.h3_selected() && pair.server_h3_selected());
        const auto* params = ngtcp2_conn_get_remote_transport_params2(pair.client_->native());
        ASSERT_NE(params, nullptr);
        EXPECT_TRUE(params->disable_active_migration == 1 && ruvia::quic_cid(std::as_bytes(std::span(params->original_dcid.data, params->original_dcid.datalen))) == pair.client_initial_dcid_ && std::ranges::equal(pair.server_reset_token_, std::as_bytes(std::span(params->stateless_reset_token))));
        const auto size = pair.client_->encode_early_transport_parameters(pbuf);
        ASSERT_TRUE(size && *size > 0U && !pair.client_->encode_early_transport_parameters(std::span(pbuf.data(), *size - 1)));
        auto resumed = ruvia::http3_quic_connection::client({.transport_ = {
                                                                 .configure_crypto_callbacks_ = ruvia::install_http3_quic_client_crypto_callbacks,
                                                                 .owner_callbacks_ = {.get_new_connection_id_ = ruvia::test::http3_test_new_connection_id},
                                                                 .source_connection_id_ = ruvia::test::http3_test_random_connection_id(16),
                                                                 .destination_connection_id_ = ruvia::test::http3_test_random_connection_id(18),
                                                                 .initial_path_ = pair.client_path_,
                                                                 .initial_timestamp_ = pair.now_,
                                                             }});
        auto unbound = ruvia::http3_quic_tls_session::server(*id.context_.native_handle());
        EXPECT_THROW(unbound.bind(resumed), std::logic_error);
        EXPECT_THROW(unbound.bind(*pair.server_), std::logic_error);
        EXPECT_EQ(ruvia::http3_quic_tls_session::bound_connection(unbound.native()), nullptr);
        EXPECT_THROW(pair.server_tls_.bind(*pair.server_), std::logic_error);
        EXPECT_EQ(ruvia::http3_quic_tls_session::bound_connection(pair.server_tls_.native()), &*pair.server_);
        EXPECT_TRUE(resumed.start_early_http3(std::span<const std::byte>(pbuf.data(), *size), *pair.client_->http3().peer_settings()) == status::accepted && resumed.http3_started());

        std::array<std::uint8_t, 32> rnd{};
        ASSERT_EQ(RAND_bytes(rnd.data(), static_cast<int>(rnd.size())), 1);
        std::array<std::byte, 64> pkt{};
        const auto random = std::as_bytes(std::span(rnd));
        EXPECT_EQ(ruvia::write_http3_quic_stateless_reset(pair.server_reset_token_, random, pkt, 20), 0U);
        EXPECT_EQ(ruvia::write_http3_quic_stateless_reset(pair.server_reset_token_, random.first(4), pkt, 21), 0U);
        ASSERT_EQ(ruvia::write_http3_quic_stateless_reset(pair.server_reset_token_, random.first(5), pkt, 21), 21U);
        EXPECT_EQ(pkt.front() & std::byte{0xc0}, std::byte{0x40});
        EXPECT_TRUE(std::ranges::equal(ruvia::byte_view(pkt).subspan(5, 16), pair.server_reset_token_));
        const auto w = ruvia::write_http3_quic_stateless_reset(pair.server_reset_token_, random, pkt, 44);
        ASSERT_EQ(w, 44U);
        EXPECT_TRUE(pair.client_->receive_datagram(pair.client_path_, NGTCP2_ECN_NOT_ECT, std::span<const std::byte>(pkt.data(), w), pair.now_).status_ == status::closed && pair.client_->stateless_reset_received());
    }
    constexpr ruvia::http_request_head_view udp{.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "localhost", .target_ = "/.well-known/masque/udp/echo.test/53/"};
    // 2. QUIC DATAGRAM FIFO, count/byte backpressure, stream-reset capacity release, and zero initial stream credit.
    {
        constexpr std::size_t pending_bytes = 128;
        in_memory_h3_pair pair(id, {.max_request_streams_ = 0, .max_pending_datagram_bytes_ = pending_bytes, .http3_ = {.settings_ = {.enable_h3_datagram_ = true}, .enable_connect_protocol_ = true}});
        pair.start_h3();
        auto& client = *pair.client_;
        EXPECT_FALSE(client.open_request_stream());
        ngtcp2_conn_extend_max_streams_bidi(pair.server_->native(), 2);
        pair.exchange();
        const auto s0 = *client.open_request_stream();
        ASSERT_EQ(client.submit_request_head(s0, udp), ruvia::http_submit_status::accepted);
        pair.exchange();
        // The first Quarter Stream ID costs one byte. A larger packet
        // cannot become writable even when nothing else is queued.
        ASSERT_EQ(client.max_datagram_payload_size(s0), pending_bytes - 1);
        std::string pkt(pending_bytes, 'x');
        EXPECT_EQ(client.submit_datagram(s0, ruvia::as_bytes(pkt)), status::invalid_state);
        for (unsigned i = 0; i < 64; ++i) {
            pkt.assign(i == 0 ? 0U : 1U, static_cast<char>(i));
            ASSERT_EQ(client.submit_datagram(s0, ruvia::as_bytes(pkt)), status::accepted);
        }
        EXPECT_EQ(client.submit_datagram(s0, {}), status::would_block);
        pair.exchange();
        unsigned rx = 0;
        for (const auto& e : pair.server_events_) {
            if (const auto* d = e.datagram()) {
                EXPECT_EQ(d->text(), std::string(rx == 0 ? 0U : 1U, static_cast<char>(rx)));
                ++rx;
            }
        }
        EXPECT_EQ(rx, 64U);
        pkt.assign(pending_bytes - 1, 'x');
        ASSERT_TRUE(client.submit_datagram(s0, ruvia::as_bytes(pkt)) == status::accepted && client.submit_datagram(s0, {}) == status::would_block);
        client.reset_stream(s0, ruvia::http3_error_code::request_cancelled);
        EXPECT_EQ(client.max_datagram_payload_size(s0), 0U);
        pair.server_events_.clear();
        pair.exchange();
        EXPECT_TRUE(std::ranges::none_of(pair.server_events_, [](const auto& event) {
            return event.datagram() != nullptr;
        }));
        const auto s1 = *client.open_request_stream();
        ASSERT_EQ(client.submit_request_head(s1, udp), ruvia::http_submit_status::accepted);
        EXPECT_EQ(client.submit_datagram(s1, ruvia::as_bytes(pkt)), status::accepted);
    }
    // 3. Unlike reset, graceful FIN must leave previously accepted datagrams
    // sendable even when a sibling's datagram is at the front of the FIFO.
    {
        in_memory_h3_pair pair(id, {.http3_ = {.settings_ = {.enable_h3_datagram_ = true}, .enable_connect_protocol_ = true}});
        pair.start_h3();
        auto& server = *pair.server_;
        const auto closing = pair.client_->open_request_stream().value();
        const auto sibling = pair.client_->open_request_stream().value();
        for (const auto stream : {closing, sibling}) {
            ASSERT_EQ(pair.client_->submit_request_head(stream, udp), ruvia::http_submit_status::accepted);
        }
        pair.exchange();
        const ruvia::http_response connected;
        for (const auto stream : {closing, sibling}) {
            ASSERT_TRUE(server.submit_connect_response_head(stream, connected));
        }
        pair.exchange();
        ASSERT_EQ(server.submit_datagram(closing, ruvia::as_bytes("a")), status::accepted);
        ASSERT_EQ(server.submit_datagram(sibling, ruvia::as_bytes("b")), status::accepted);
        ASSERT_EQ(server.submit_datagram(closing, ruvia::as_bytes("c")), status::accepted);
        ASSERT_EQ(server.finish_stream(closing), ruvia::http_finish_status::accepted);
        EXPECT_EQ(server.submit_datagram(closing, {}), status::invalid_state);
        pair.exchange();
        std::string received;
        for (const auto& event : pair.client_events_) {
            if (const auto* data = event.datagram()) {
                EXPECT_EQ(data->stream_id(), data->text() == "b" ? sibling : closing);
                received.append(data->text());
            } else if (const auto* end = event.tunnel_end()) {
                EXPECT_EQ(end->stream_id(), closing);
                received.push_back('!');
            }
        }
        EXPECT_EQ(received, "abc!");
    }
}

TEST(Ruvia, http3_quic_datagram_frame_and_path_limits_before_fin) {
    using status = ruvia::http3_quic_status;
    ruvia::test::tls_identity id("localhost");
    ruvia::configure_http3_server_tls_context(*id.context_.native_handle(), ruvia::http3_quic_early_data::disabled);
    constexpr ruvia::http_request_head_view udp{.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "localhost", .target_ = "/.well-known/masque/udp/echo.test/53/"};
    // A one-byte Quarter Stream ID alone costs three frame bytes. Growing
    // Datagram Data from 63 to 64 bytes also grows the Length field.
    const auto check = [&](std::uint64_t frame, std::uint64_t packet, std::optional<std::size_t> expected) {
        SCOPED_TRACE(frame);
        SCOPED_TRACE(packet);
        in_memory_h3_pair pair(id, {.http3_ = {.settings_ = {.enable_h3_datagram_ = true}, .enable_connect_protocol_ = true}, .client_max_udp_payload_size_ = 2048, .server_max_datagram_frame_size_ = frame, .server_max_udp_payload_size_ = packet});
        pair.start_h3();
        auto& client = *pair.client_;
        const auto stream = client.open_request_stream().value();
        ASSERT_EQ(client.submit_request_head(stream, udp), ruvia::http_submit_status::accepted);
        pair.exchange();
        const ruvia::http_response connected;
        ASSERT_TRUE(pair.server_->submit_connect_response_head(stream, connected));
        pair.exchange();
        const auto limit = client.max_datagram_payload_size(stream);
        if (expected) {
            ASSERT_EQ(limit, *expected);
        } else {
            ASSERT_GT(limit, 0U);
            EXPECT_LT(limit, packet);
            EXPECT_LT(limit, ngtcp2_conn_get_path_max_tx_udp_payload_size2(client.native()));
        }
        std::string data(limit + 1, 'x');
        EXPECT_EQ(client.submit_datagram(stream, ruvia::as_bytes(data)), status::invalid_state);
        data.pop_back();
        const bool fits = frame >= 3;
        ASSERT_EQ(client.submit_datagram(stream, ruvia::as_bytes(data)), fits ? status::accepted : status::invalid_state);
        ASSERT_EQ(client.finish_stream(stream), ruvia::http_finish_status::accepted);
        pair.exchange();
        bool received = false, ended = false;
        for (const auto& event : pair.server_events_) {
            if (const auto* datagram = event.datagram()) {
                EXPECT_FALSE(received || ended);
                EXPECT_EQ(datagram->text(), data);
                received = true;
            } else if (const auto* end = event.tunnel_end()) {
                EXPECT_EQ(end->stream_id(), stream);
                ended = true;
            }
        }
        EXPECT_EQ(received, fits);
        EXPECT_TRUE(ended);
    };
    // RFC 9221 §3: absent max_datagram_frame_size disables native
    // datagrams in this direction, not the CONNECT-UDP stream.
    check(0, 1200, 0);
    check(2, 1200, 0);
    check(3, 1200, 0);
    check(65, 1200, 62);
    check(66, 1200, 62);
    check(67, 1200, 63);
    check(65535, 1200, std::nullopt);
    check(65535, 65527, std::nullopt);
}

struct quic_peer_state final {
    enum class handshake_mode { normal,
        delay_control_credit,
        withhold_confirmation };
    handshake_mode handshake_{};
    bool started_{};
    bool defer_output_{};
    std::optional<std::uint64_t> transport_error_{};
};

// One real QUIC session with selectable transport limits and SETTINGS.
template <typename handler_type>
ruvia::task<void> serve_quic_peer(asio::ip::udp::socket& socket, SSL_CTX& context, quic_pair_options options, quic_peer_state& state, handler_type handle) {
    auto tls = ruvia::http3_quic_tls_session::server(context);
    std::optional<ruvia::http3_quic_connection> connection;
    const auto local = loopback_endpoint(socket.local_endpoint().port());
    ruvia::quic_timestamp now = NGTCP2_SECONDS;
    std::array<std::byte, 2048> packet;
    while (socket.is_open()) {
        asio::ip::udp::endpoint sender;
        const auto received = co_await ruvia::async_asio<std::size_t>([&](auto done) {
            socket.async_receive_from(asio::buffer(packet), sender, std::move(done));
        });
        if (!socket.is_open()) {
            co_return;
        }
        if (received.code()) {
            throw std::system_error(received.code());
        }
        now += NGTCP2_MILLISECONDS;
        const auto bytes = std::span<const std::byte>(packet.data(), received.value());
        const ruvia::http3_quic_path path{local, loopback_endpoint(sender.port())};
        if (!connection) {
            auto config = accept_initial(bytes, path, now, options);
            if (state.handshake_ == quic_peer_state::handshake_mode::withhold_confirmation) {
                config.disable_active_migration_ = false;
            }
            connection.emplace(ruvia::http3_quic_connection::server(config));
            if (state.handshake_ == quic_peer_state::handshake_mode::delay_control_credit) {
                auto* native = connection->native();
                auto params = *ngtcp2_conn_get_local_transport_params2(native);
                params.initial_max_streams_uni = 2;
                if (ngtcp2_conn_set_local_transport_params(native, &params) != 0) {
                    throw std::runtime_error("failed to limit peer control streams");
                }
            }
            tls.bind(*connection);
        }
        const auto input = connection->receive_datagram(path, NGTCP2_ECN_NOT_ECT, bytes, now);
        if (input.status_ == ruvia::http3_quic_status::closed) {
            state.transport_error_ = input.transport_error_code_;
            co_return;
        }
        EXPECT_EQ(input.status_, ruvia::http3_quic_status::accepted);
        if (!state.started_ && connection->handshake_completed()) {
            EXPECT_EQ(connection->start_http3(), ruvia::http3_quic_status::accepted);
            state.started_ = true;
            if (state.handshake_ == quic_peer_state::handshake_mode::delay_control_credit) {
                ngtcp2_conn_extend_max_streams_uni(connection->native(), 3);
            } else if (state.handshake_ == quic_peer_state::handshake_mode::withhold_confirmation) {
                state.defer_output_ = true;
            }
        }
        while (auto event = connection->next_event()) {
            handle(*connection, *event);
        }
        if (state.defer_output_) {
            continue;
        }
        for (;;) {
            const auto output = connection->next_datagram(packet, now);
            if (output.status_ == ruvia::http3_quic_status::would_block) {
                break;
            }
            if (output.status_ != ruvia::http3_quic_status::accepted || !output.written_bytes_) {
                throw std::runtime_error("failed to send HTTP/3 test datagram");
            }
            const auto sent = co_await ruvia::async_asio<std::size_t>([&](auto done) {
                socket.async_send_to(asio::buffer(packet.data(), output.written_bytes_), sender, std::move(done));
            });
            if (!socket.is_open()) {
                co_return;
            }
            if (sent.code()) {
                throw std::system_error(sent.code());
            }
        }
    }
}

TEST(Ruvia, http3_client_requires_negotiated_alpn_before_writing_requests) {
    ruvia::test::tls_identity identity("localhost");
    ruvia::configure_http3_server_tls_context(*identity.context_.native_handle());
    // Both TLS peers omit ALPN. Even a fast handshake rejection must
    // respect the minimum delay before the next address is attempted.
    SSL_CTX_set_alpn_select_cb(identity.context_.native_handle(), nullptr, nullptr);
    run_on_pool(1, [&identity](ruvia::worker_ref loop) -> ruvia::task<void> {
        asio::ip::udp::socket peer(ruvia::asio_context(loop), {asio::ip::address_v4::loopback(), 0});
        const auto url = "https://localhost:" + std::to_string(peer.local_endpoint().port());
        ruvia::http_client_config cfg{.base_url_ = url, .dial_host_ = "127.0.0.1", .request_timeout_ = 3s, .versions_ = {.http1_ = false, .http2_ = false, .http3_ = true}};
        cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
        asio::ip::udp::socket next(ruvia::asio_context(loop), {asio::ip::address_v4::loopback(), 0});
        const std::array addresses{loopback_endpoint(peer.local_endpoint().port()), loopback_endpoint(next.local_endpoint().port())};
        quic_peer_state state, next_state;
        ruvia::task_group tasks(loop);
        ruvia::worker_timer_registration timeout;
        if (!timeout.schedule(loop, std::chrono::steady_clock::now() + 3s, [&peer, &next](ruvia::worker_timer_status) noexcept {
            std::error_code ignored;
            peer.close(ignored);
            next.close(ignored);
        })) {
            throw std::runtime_error("cannot bound QUIC peer wait");
        }
        const auto no_request = [](ruvia::http3_quic_connection&, const ruvia::http3_event& event) {
            EXPECT_EQ(event.request_head(), nullptr);
        };
        std::exception_ptr failure;
        try {
            tasks.spawn(serve_quic_peer(peer, *identity.context_.native_handle(), {}, state, no_request));
            tasks.spawn(serve_quic_peer(next, *identity.context_.native_handle(), {}, next_state, no_request));
            co_await with_client(loop, cfg, [&addresses](ruvia::http_client& owner) -> ruvia::task<void> {
                const auto client = owner.executor();
                client.update_dns(addresses);
                const auto started = std::chrono::steady_clock::now();
                auto result = co_await client.get("/").send();
                EXPECT_GE(std::chrono::steady_clock::now() - started, 10ms);
                EXPECT_FALSE(result);
                if (!result) {
                    EXPECT_EQ(result.error().code(), ruvia::http_client_errc::protocol_unavailable);
                    EXPECT_FALSE(result.error().request_written());
                }
            });
        } catch (...) {
            failure = std::current_exception();
        }
        co_await tasks.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
        EXPECT_EQ(state.transport_error_, 0x0178U);
        EXPECT_EQ(next_state.transport_error_, 0x0178U);
    });
}

TEST(Ruvia, http3_migration_waiting_for_handshake_confirmation_allows_worker_cancellation) {
    ruvia::test::tls_identity identity("localhost");
    ruvia::configure_http3_server_tls_context(*identity.context_.native_handle(), ruvia::http3_quic_early_data::disabled);
    run_on_pool(1, [&identity](ruvia::worker_ref loop) -> ruvia::task<void> {
        asio::ip::udp::socket peer(ruvia::asio_context(loop), {asio::ip::address_v4::loopback(), 0});
        const auto url = "https://localhost:" + std::to_string(peer.local_endpoint().port());
        ruvia::http_client_config cfg{.base_url_ = url, .dial_host_ = "127.0.0.1", .request_timeout_ = 3s, .versions_ = {.http1_ = false, .http2_ = false, .http3_ = true}};
        cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
        quic_peer_state state{.handshake_ = quic_peer_state::handshake_mode::withhold_confirmation};
        ruvia::http_client owner(loop, cfg);
        ruvia::task_group tasks(loop);
        ruvia::stop_source stop;
        std::optional<std::error_code> outcome;
        // Start migration only once the client can send requests. The peer
        // holds HANDSHAKE_DONE, so a different task must be able to cancel it.
        tasks.spawn(serve_quic_peer(peer, *identity.context_.native_handle(), {}, state, [&tasks, &owner, &stop, &outcome](ruvia::http3_quic_connection&, const ruvia::http3_event& event) {
            if (event.request_head()) {
                tasks.spawn([](ruvia::http_executor client, ruvia::stop_token token, std::optional<std::error_code>& result) -> ruvia::task<void> {
                    auto migrated = co_await client.with_options({.timeout_ = 1s, .stop_token_ = token}).migrate(ruvia::ip_address("127.0.0.1"));
                    if (!migrated) {
                        result = migrated.error().code();
                    }
                }(owner.executor(), stop.token(), outcome));
                tasks.spawn([](ruvia::worker_ref worker, ruvia::stop_source& source) -> ruvia::task<void> {
                    (void)co_await ruvia::sleep_for(worker, 10ms);
                    source.request_stop();
                }(owner.worker(), stop));
            }
        }));
        std::exception_ptr failure;
        try {
            auto result = co_await owner.executor().get("/wait").send();
            EXPECT_FALSE(result);
        } catch (...) {
            failure = std::current_exception();
        }
        std::error_code ignored;
        peer.close(ignored);
        co_await tasks.join();
        co_await owner.shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
        EXPECT_EQ(outcome, std::make_error_code(std::errc::operation_canceled));
    });
}

TEST(Ruvia, http3_client_stream_admission_timeout_preserves_active_tunnel) {
    ruvia::test::tls_identity identity("localhost");
    ruvia::configure_http3_server_tls_context(*identity.context_.native_handle(), ruvia::http3_quic_early_data::disabled);
    run_on_pool(1, [&identity](ruvia::worker_ref loop) -> ruvia::task<void> {
        asio::ip::udp::socket peer(ruvia::asio_context(loop), {asio::ip::address_v4::loopback(), 0});
        const auto url = "https://localhost:" + std::to_string(peer.local_endpoint().port());
        ruvia::http_client_config cfg{.base_url_ = url, .dial_host_ = "127.0.0.1", .request_timeout_ = 3s, .versions_ = {.http1_ = false, .http2_ = false, .http3_ = true}};
        cfg.connection_limits_.max_open_ = 1;
        cfg.http3_.max_concurrent_streams_ = 2;
        cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
        // The client must resume control stream setup when MAX_STREAMS arrives.
        quic_peer_state state{.handshake_ = quic_peer_state::handshake_mode::delay_control_credit};
        ruvia::task_group tasks(loop);
        // Withhold all packets (including ACKs) from the first DATA until
        // FIN. A write awaiting peer acknowledgement would deadlock here.
        tasks.spawn(serve_quic_peer(peer, *identity.context_.native_handle(), {.max_request_streams_ = 1}, state, [&state](ruvia::http3_quic_connection& connection, const ruvia::http3_event& event) {
            if (const auto* head = event.request_head()) {
                EXPECT_EQ(head->request_view().method_, "CONNECT");
                ruvia::http_response response;
                response.status(ruvia::http_status::ok);
                EXPECT_TRUE(connection.submit_connect_response_head(head->stream_id(), response).has_value());
            } else if (const auto* data = event.data()) {
                state.defer_output_ = true;
                EXPECT_EQ(connection.submit_data(data->stream_id(), data->text()).status_, ruvia::http_data_submit_status::complete);
            } else if (const auto* end = event.tunnel_end()) {
                state.defer_output_ = false;
                EXPECT_EQ(connection.finish_stream(end->stream_id()), ruvia::http_finish_status::accepted);
            }
        }));
        std::exception_ptr failure;
        try {
            co_await with_client(loop, cfg, [](ruvia::http_client& owner) -> ruvia::task<void> {
                const auto client = owner.executor();
                auto opened = unwrap_client(co_await client.connect("echo.test:443").open());
                if (!opened.tunnel()) {
                    ADD_FAILURE() << "CONNECT was rejected";
                    co_return;
                }
                auto& tunnel = *opened.tunnel();
                // No stream ID yet: the queued producer and response must
                // both observe the admission timeout, not a generic stop.
                auto upload = unwrap_client(co_await client.post("/waiting").configure({.timeouts_ = {.acquire_ = 100ms}}).upload());
                const auto written = co_await upload.body().write("pending");
                EXPECT_FALSE(written);
                if (!written) {
                    EXPECT_EQ(written.error().code(), std::errc::timed_out);
                    EXPECT_FALSE(written.error().request_written());
                }
                auto waiting = co_await upload.response();
                EXPECT_FALSE(waiting);
                if (!waiting) {
                    EXPECT_EQ(waiting.error().code(), std::errc::timed_out);
                    EXPECT_FALSE(waiting.error().request_written());
                    const auto* info = waiting.error().connection_info();
                    EXPECT_TRUE(info && info->id_ == tunnel.connection_info().id_);
                }
                const std::string prefix(3072, 'x');
                ruvia::http_client_test::check_client(co_await tunnel.stream().write(prefix));
                ruvia::http_client_test::check_client(co_await tunnel.stream().write("still open"));
                ruvia::http_client_test::check_client(co_await tunnel.stream().finish());
                std::string echoed;
                while (auto chunk = unwrap_client(co_await tunnel.stream().read_text())) {
                    echoed.append(*chunk);
                }
                EXPECT_EQ(echoed, prefix + "still open");
            });
        } catch (...) {
            failure = std::current_exception();
        }
        std::error_code ignored;
        peer.close(ignored);
        co_await tasks.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, http3_websocket_reselects_tcp_without_replaying_or_disabling_alt_svc) {
    ruvia::test::tls_identity identity("localhost");
    ruvia::configure_http3_server_tls_context(*identity.context_.native_handle(), ruvia::http3_quic_early_data::disabled);
    asio::io_context ports;
    ruvia::test::tcp_port_reservation tcp(ports);
    const ruvia::https_service service{.port_ = tcp.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}}}};
    ruvia::test::standalone_server_runner origin([](ruvia::router& router_val) {
        struct learn_controller final {
            static void routes(ruvia::routes& routes) {
                routes.get("/learn", &learn_controller::learn);
                routes.websocket("/socket", &learn_controller::socket, {.subprotocols_ = {"chat"}, .require_subprotocol_ = true});
            }

        private:
            ruvia::task<ruvia::http_response> learn(ruvia::buffered_context& ctx) {
                co_return make_route_response(ctx);
            }
            ruvia::task<void> socket(ruvia::upgraded_context& ctx, ruvia::websocket& ws) {
                EXPECT_FALSE(ctx.request().header("alt-used"));
                EXPECT_EQ(ctx.request().header("x-client"), "edge");
                EXPECT_EQ(ctx.request().query("room"), "1");
                const std::string_view protocol = ctx.request().protocol_version() == ruvia::http_protocol_version::http2 ? "h2" : "http/1.1";
                ruvia::http_client_test::check_client(co_await ws.text(protocol));
            }
        };
        router_val.controller<learn_controller>();
    }, {.listener_ = ruvia::listen_config{.address_ = "127.0.0.1", .service_ = service}});

    const auto url = "https://localhost:" + std::to_string(tcp.endpoint().port());
    run_on_pool(1, [&](ruvia::worker_ref loop) -> ruvia::task<void> {
        enum class scenario {
            negotiate,
            http1_single_slot,
            rejected,
            misdirected,
        };
        for (const auto mode : {scenario::negotiate, scenario::http1_single_slot, scenario::rejected, scenario::misdirected}) {
            SCOPED_TRACE(static_cast<int>(mode));
            const bool misdirected = mode == scenario::misdirected;
            const bool enabled = mode == scenario::rejected || misdirected;
            const auto rejection = misdirected ? ruvia::http_status::misdirected_request : ruvia::http_status::forbidden;
            const bool single_slot = mode == scenario::http1_single_slot;
            asio::ip::udp::socket alternative(ruvia::asio_context(loop), {asio::ip::address_v4::loopback(), 0});
            const auto port = alternative.local_endpoint().port();
            ruvia::http_client_config cfg{.base_url_ = url, .dial_host_ = "127.0.0.1", .request_timeout_ = 3s, .versions_ = {.http3_ = true}};
            cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
            cfg.connection_limits_.max_open_ = single_slot ? 1 : 2;
            quic_peer_state state;
            ruvia::task_group tasks(loop);
            tasks.spawn(serve_quic_peer(alternative, *identity.context_.native_handle(), {.http3_ = {.enable_connect_protocol_ = enabled}}, state, [enabled, rejection](ruvia::http3_quic_connection& connection, const ruvia::http3_event& event) {
                const auto* head = event.request_head();
                if (!head) {
                    return;
                }
                const auto request = head->request_view();
                const bool websocket = request.method_ == "CONNECT";
                if (websocket) {
                    EXPECT_TRUE(enabled);
                    EXPECT_EQ(request.protocol_, "websocket");
                    EXPECT_EQ(request.path_, "/socket?room=1");
                } else {
                    EXPECT_EQ(request.method_, "GET");
                    EXPECT_EQ(request.path_, "/after");
                    EXPECT_EQ(head->stream_id(), enabled ? 4U : 0U);
                }
                ruvia::http_response response;
                response.status(websocket ? rejection : ruvia::http_status::no_content);
                EXPECT_TRUE(connection.submit_response_head(head->stream_id(), response));
            }));
            std::exception_ptr failure;
            try {
                co_await with_client(loop, cfg, [&](ruvia::http_client& owner) -> ruvia::task<void> {
                    const auto client = owner.executor();
                    auto learn = unwrap_client(co_await client.get("/learn").set_header("x-advertise-alternative", "h3=\":" + std::to_string(port) + "\"").send());
                    (void)co_await read_text(learn);
                    auto versions = cfg.versions_;
                    if (single_slot) {
                        versions.http2_ = false;
                    }
                    auto opened = co_await client.websocket("/socket?room=1").set_header("x-client", "edge").subprotocol("chat").configure({.allow_replay_ = false, .versions_ = versions}).connect();
                    EXPECT_TRUE(state.started_);
                    if (enabled) {
                        EXPECT_FALSE(opened);
                        if (!opened) {
                            EXPECT_EQ(opened.error().code(), ruvia::http_client_errc::handshake_rejected);
                            EXPECT_EQ(opened.error().status(), rejection);
                            EXPECT_TRUE(opened.error().request_written());
                        }
                        if (misdirected) {
                            auto after = unwrap_client(co_await client.get("/learn").send());
                            EXPECT_NE(after.protocol_version(), ruvia::http_protocol_version::http3);
                            EXPECT_TRUE(after.ok());
                            (void)co_await read_text(after);
                            co_return;
                        }
                    } else {
                        auto ws = unwrap_client(std::move(opened));
                        EXPECT_EQ(ws.subprotocol(), "chat");
                        const auto greeting = unwrap_client(co_await ws.read());
                        EXPECT_TRUE(greeting && greeting->text() == (versions.http2_ ? "h2" : "http/1.1"));
                        ruvia::http_client_test::check_client(co_await ws.close());
                        if (single_slot) {
                            co_return;
                        }
                        const auto strict = co_await client.websocket("/strict").configure({.dial_port_ = ruvia::port_number(port), .versions_ = ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true}}).connect();
                        EXPECT_FALSE(strict);
                        if (!strict) {
                            EXPECT_EQ(strict.error().code(), ruvia::http_client_errc::protocol_unavailable);
                            EXPECT_FALSE(strict.error().request_written());
                        }
                        const auto tunnel = co_await client.connect("proxy.test").protocol("custom").target("/tunnel").open();
                        EXPECT_FALSE(tunnel);
                        if (!tunnel) {
                            EXPECT_EQ(tunnel.error().code(), ruvia::http_client_errc::protocol_unavailable);
                            EXPECT_FALSE(tunnel.error().request_written());
                        }
                    }
                    auto after = unwrap_client(co_await client.get("/after").send());
                    EXPECT_EQ(after.protocol_version(), ruvia::http_protocol_version::http3);
                    EXPECT_EQ(after.status(), ruvia::http_status::no_content);
                    (void)co_await read_text(after);
                });
            } catch (...) {
                failure = std::current_exception();
            }
            std::error_code ignored;
            alternative.close(ignored);
            co_await tasks.join();
            if (failure) {
                std::rethrow_exception(failure);
            }
        }
    });
}

TEST(Ruvia, http3_alt_svc_scopes_421_to_the_selected_service_and_origin) {
    auto& server = h3_group_server::shared();
    auto cfg = server.outbound_config(false);
    cfg.base_url_ = "https://a.localhost";
    cfg.dial_host_ = "127.0.0.1";
    cfg.dial_port_ = server.enabled_tcp_port();
    cfg.versions_ = {.http2_ = false, .http3_ = true};
    const auto first = std::to_string(server.enabled_endpoint().port());
    const auto second = std::to_string(server.disabled_endpoint().port());
    const auto advertise = "h3=\":" + first + "\"";
    const auto both = advertise + ", h3=\":" + second + "\"";
    run_on_pool(1, [&](ruvia::worker_ref loop) -> ruvia::task<void> {
        co_await with_client(loop, cfg, [&](ruvia::http_client& owner) -> ruvia::task<void> {
            const auto client = owner.executor();
            const auto tcp = ruvia::http_protocol_version::http11;
            const auto h3 = ruvia::http_protocol_version::http3;
            const auto reject = [&](ruvia::http_client_request_options options, std::string_view field, ruvia::http_protocol_version version) -> ruvia::task<void> {
                auto response = unwrap_client(co_await client.get("/resumption/misdirected").configure(std::move(options)).set_header("x-advertise-alternative", field).set_header("Alt-Used", "caller.example").send());
                EXPECT_EQ(response.status(), ruvia::http_status::misdirected_request);
                EXPECT_EQ(response.protocol_version(), version);
                EXPECT_EQ(response.header("alt-svc"), field);
                (void)co_await read_text(response);
            };
            const auto fetch = [&](ruvia::http_client_request_options options, std::string_view field, ruvia::http_protocol_version version, std::optional<std::string_view> used = std::nullopt) -> ruvia::task<void> {
                auto response = unwrap_client(co_await client.get("/resumption/route").configure(std::move(options)).set_header("x-advertise-alternative", field).send());
                EXPECT_TRUE(response.ok());
                EXPECT_EQ(response.protocol_version(), version);
                EXPECT_EQ(response.header("x-received-alt-used"), used);
                (void)co_await read_text(response);
            };

            // A 421 from the origin can neither install an alternative nor clear one.
            co_await reject({}, advertise, tcp);
            co_await fetch({}, both, tcp);
            co_await reject({.versions_ = ruvia::http_client_versions{.http2_ = false}}, "clear", tcp);

            // Same dial endpoint and SNI, but neither a different host nor a different port shares the entry.
            co_await fetch(route_options("c.localhost", "a.localhost"), advertise, tcp);
            co_await fetch(route_options("a.localhost:8443"), "clear", tcp);
            auto direct = route_options("a.localhost");
            direct.dial_port_ = ruvia::port_number(server.enabled_endpoint().port());
            direct.versions_ = {.http1_ = false, .http2_ = false, .http3_ = true};
            co_await reject(std::move(direct), "clear", h3);

            // Reject the first alternative, preserving the second even though the 421 says clear.
            auto rejected = unwrap_client(co_await client.get("/resumption/misdirected").configure(route_options("A.LOCALHOST:443", "a.localhost")).set_header("x-advertise-alternative", "clear").send());
            EXPECT_EQ(rejected.status(), ruvia::http_status::misdirected_request);
            EXPECT_EQ(rejected.header("x-received-alt-used"), "A.LOCALHOST:" + first);
            auto next = unwrap_client(co_await client.get("/resumption/misdirected").set_header("x-advertise-alternative", advertise).send());
            EXPECT_EQ(next.status(), ruvia::http_status::misdirected_request);
            EXPECT_EQ(next.header("x-received-alt-used"), "a.localhost:" + second);
            (void)co_await read_text(rejected);
            (void)co_await read_text(next);
            co_await fetch({}, advertise, tcp);
            co_await reject({}, advertise, h3);
            co_await fetch({}, "clear", tcp);
            co_await fetch(route_options("c.localhost", "a.localhost"), "clear", h3, "c.localhost:" + first);
        });
    });
}

TEST(Ruvia, http3_outbound_alt_svc_isolation_425_retry_origin_reprioritize_and_san) {
    auto& server = h3_group_server::shared();
    const auto tcp_port = server.enabled_tcp_port(), udp_port = server.enabled_endpoint().port();
    const std::string tcp_url = "https://localhost:" + std::to_string(tcp_port);
    auto alt_cfg = server.outbound_config(false);
    alt_cfg.base_url_ = tcp_url;
    alt_cfg.dial_host_ = "127.0.0.1";
    alt_cfg.versions_ = {.http3_ = true};
    alt_cfg.idle_timeout_ = 10s;
    auto iso_cfg = server.outbound_config(false);
    iso_cfg.idle_timeout_ = 10s;
    auto feat_cfg = server.outbound_config(true);
    feat_cfg.advertisements_.receive_origins_ = true;
    auto decomp_cfg = server.outbound_config(false);
    decomp_cfg.connection_limits_.max_open_ = 1;
    decomp_cfg.max_decompressed_response_bytes_ = 64;
    decomp_cfg.idle_timeout_ = 10s;
    const auto retry_cfg = server.retry_outbound_config();

    run_on_pool(1, [&](ruvia::worker_ref loop) -> ruvia::task<void> {
        // 1. Alt-Svc per route, Alt-Used, direct H3, and explicit advertised upload.
        co_await with_client(loop, alt_cfg, [tcp_port, udp_port](ruvia::http_client& owner) -> ruvia::task<void> {
            const auto c = owner.executor();
            const auto auth_a = "a.localhost:" + std::to_string(tcp_port);
            const auto fetch = [](ruvia::http_executor ex, std::string auth, std::optional<std::string_view> caller = std::nullopt) -> ruvia::task<std::pair<ruvia::http_protocol_version, std::optional<std::string>>> {
                auto req = ex.get("/resumption/route").configure(route_options(auth));
                if (caller) {
                    req.set_header("Alt-Used", *caller);
                }
                auto r = unwrap_client(co_await std::move(req).send());
                auto h = r.header("x-received-alt-used");
                std::optional<std::string> owned = h ? std::optional<std::string>(*h) : std::nullopt;
                (void)co_await read_text(r);
                co_return std::pair{r.protocol_version(), std::move(owned)};
            };
            const auto r1 = co_await fetch(c, auth_a);
            const auto r2 = co_await fetch(c, auth_a);
            EXPECT_TRUE(r1.first != ruvia::http_protocol_version::http3 && !r1.second && r2.first == ruvia::http_protocol_version::http3 && r2.second == std::optional("a.localhost:" + std::to_string(udp_port)));
            EXPECT_EQ((co_await fetch(c, auth_a, "caller.example:8443")).second, std::optional<std::string>("caller.example:8443"));
            EXPECT_NE((co_await fetch(c, "b.localhost:" + std::to_string(tcp_port))).first, ruvia::http_protocol_version::http3);

            auto direct_opts = route_options("a.localhost:443");
            direct_opts.versions_ = {.http1_ = false, .http2_ = false, .http3_ = true};
            direct_opts.dial_port_ = ruvia::port_number(udp_port);
            auto direct = unwrap_client(co_await c.get("/resumption/route").configure(std::move(direct_opts)).send());
            EXPECT_TRUE(direct.protocol_version() == ruvia::http_protocol_version::http3 && !direct.header("x-received-alt-used"));
            (void)co_await read_text(direct);

            const auto explicit_ep = "localhost:" + std::to_string(udp_port);
            auto tcp_opts = route_options(auth_a);
            tcp_opts.versions_ = {.http2_ = false, .http3_ = false};
            auto adv = unwrap_client(co_await c.get("/resumption/route").configure(std::move(tcp_opts)).set_header("x-advertise-alternative", "h3=\"" + explicit_ep + '"').send());
            (void)co_await read_text(adv);
            auto up = unwrap_client(co_await c.post("/resumption/route").configure(route_options(auth_a)).upload());
            EXPECT_TRUE((co_await up.body().write(std::string_view("streamed"))).has_value() && (co_await up.body().finish()).has_value());
            auto ur = unwrap_client(co_await up.response());
            EXPECT_TRUE(ur.protocol_version() == ruvia::http_protocol_version::http3 && ur.header("x-received-alt-used") == explicit_ep);
            (void)co_await read_text(ur);
        });
        // 2. SNI coalescing/isolation.
        co_await with_client(loop, iso_cfg, [udp_port](ruvia::http_client& owner) -> ruvia::task<void> {
            const auto c = owner.executor();
            const auto auth = [udp_port](std::string_view h) {
                return std::string(h) + ":" + std::to_string(udp_port);
            };
            const auto a = co_await observe_route(c, route_options(auth("a.localhost")));
            const auto shared = co_await observe_route(c, route_options(auth("c.localhost"), "a.localhost"));
            const auto b = co_await observe_route(c, route_options(auth("b.localhost")));
            EXPECT_TRUE(a.sni_ == "a.localhost" && !a.reused_ && shared.sni_ == "a.localhost" && shared.conn_ == a.conn_ && b.sni_ == "b.localhost" && b.conn_ != a.conn_ && c.stats().open_connections_ == 2U);
        });
        // 3. 0-RTT ticket scoping + 425 auto-retry + ORIGIN + reprioritize + Retry + decompression budget recovery.
        co_await with_client(loop, feat_cfg, [&](ruvia::http_client& owner) -> ruvia::task<void> {
            auto c = owner.executor();
            const auto after_idle = [&](ruvia::http_client_request_options opts) -> ruvia::task<route_obs> {
                (void)co_await ruvia::sleep_for(loop, 250ms);
                co_return co_await observe_route(c, std::move(opts));
            };
            const auto auth_a = "a.localhost:" + std::to_string(udp_port);
            EXPECT_FALSE((co_await observe_route(c, route_options(auth_a))).early_);
            bool resumed = false;
            for (int i = 0; i < 8 && !resumed; ++i) {
                resumed = (co_await after_idle(route_options(auth_a))).early_;
            }
            EXPECT_TRUE(resumed);
            auto once = route_options(auth_a);
            once.allow_replay_ = false;
            EXPECT_FALSE((co_await after_idle(std::move(once))).early_);
            auto forwarded = route_options(auth_a);
            forwarded.field_source_ = ruvia::http_request_field_source::forwarded;
            EXPECT_FALSE((co_await after_idle(std::move(forwarded))).early_);
            EXPECT_FALSE((co_await after_idle(route_options(auth_a, std::nullopt, "127.0.0.1"))).early_);
            EXPECT_FALSE((co_await after_idle(route_options("b.localhost:" + std::to_string(udp_port)))).early_);

            EXPECT_EQ(co_await get_text(c, "/resumption/safe"), "one-rtt");
            (void)co_await ruvia::sleep_for(owner.worker(), 250ms);
            const auto before = early_retries.load();
            auto r425 = unwrap_client(co_await c.get("/resumption/retry").query("slow", "1").configure({.timeouts_ = {.acquire_ = 150ms}}).send());
            EXPECT_TRUE(co_await read_text(r425) == "retried" && early_retries.load() - before == 1U);
            (void)co_await ruvia::sleep_for(owner.worker(), 250ms);
            auto previous_hop = unwrap_client(co_await c.get("/resumption/retry").set_header("Early-Data", "1").send());
            EXPECT_EQ(previous_hop.status(), ruvia::http_status::too_early);
            EXPECT_TRUE(co_await read_text(previous_hop) == "retry" && early_retries.load() - before == 2U);
            (void)co_await ruvia::sleep_for(owner.worker(), 250ms);
            auto rbody = unwrap_client(co_await c.get("/resumption/body").body("buffered").send());
            EXPECT_EQ(co_await read_text(rbody), "one-rtt:buffered");
            auto radv = unwrap_client(co_await c.get("/resumption/advertise").set_header("priority", "u=4, i").send());
            EXPECT_TRUE(co_await read_text(radv) == "u=4,i=1" && radv.header("priority") == std::optional<std::string_view>("u=2, i"));
            const auto adv = c.next_advertisement();
            EXPECT_TRUE(adv && adv->origins() != nullptr && adv->protocol_version() == ruvia::http_protocol_version::http3);
            if (adv && adv->origins() != nullptr) {
                EXPECT_EQ(adv->origins()->origins_, (std::vector<std::string>{"https://localhost:8443", "https://api.localhost:8443"}));
            }
            auto rpri = unwrap_client(co_await c.get("/resumption/reprioritize").set_header("priority", "u=6").send());
            const auto first = co_await rpri.body().read_text();
            EXPECT_TRUE(first && *first && **first == "u=6,i=0\n" && rpri.reprioritize({.urgency_ = ruvia::http_priority_urgency(1), .incremental_ = true}).has_value());
            std::string rem;
            while (auto chunk = unwrap_client(co_await rpri.body().read_text())) {
                rem.append(*chunk);
            }
            EXPECT_EQ(rem, "u=1,i=1");
        });
        co_await with_client(loop, retry_cfg, [](ruvia::http_client& owner) -> ruvia::task<void> {
            EXPECT_EQ(co_await get_text(owner.executor(), "/resumption/safe"), "one-rtt");
        });
        co_await with_client(loop, decomp_cfg, [](ruvia::http_client& owner) -> ruvia::task<void> {
            auto r = unwrap_client(co_await owner.executor().get("/resumption/gzip").send());
            const auto body = co_await r.body().read_text();
            EXPECT_TRUE(!body && body.error().code() == ruvia::make_error_code(ruvia::http_client_errc::response_too_large));
            auto rec = unwrap_client(co_await owner.executor().get("/resumption/safe").send());
            EXPECT_TRUE(co_await read_text(rec) == "one-rtt" && rec.connection_info().id_ == r.connection_info().id_);
        });
    });
    EXPECT_THROW((ruvia::test::http3_test_client(server.enabled_endpoint(), shared_identity().ca_file_, "other.example", 3s)), std::runtime_error);
}

TEST(Ruvia, http3_outbound_migration_cid_replenishment_and_cancellation) {
    auto& server = h3_group_server::shared();
    auto cfg = server.outbound_config(false);
    cfg.idle_timeout_ = 30s;
    run_on_pool(1, [&](ruvia::worker_ref loop) -> ruvia::task<void> {
        co_await with_client(loop, cfg, [](ruvia::http_client& owner) -> ruvia::task<void> {
            auto c = owner.executor();
            auto first = unwrap_client(co_await c.get("/resumption/worker").send());
            const auto worker = co_await read_text(first);
            ruvia::stop_source stop;
            stop.request_stop();
            const auto cancelled = co_await c.with_options({.timeout_ = 1ms, .stop_token_ = stop.token()}).migrate(ruvia::ip_address("127.0.0.1"));
            EXPECT_TRUE(!cancelled && cancelled.error().code() == std::make_error_code(std::errc::operation_canceled));
            const auto expired = co_await c.with_options({.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point{})}).migrate(ruvia::ip_address("127.0.0.1"));
            EXPECT_TRUE(!expired && expired.error().code() == std::errc::timed_out);
            auto reused = unwrap_client(co_await c.get("/resumption/worker").send());
            EXPECT_EQ(reused.connection_info().id_, first.connection_info().id_);
            EXPECT_EQ(co_await read_text(reused), worker);
            for (int i = 0; i < 5; ++i) {
                ruvia::http_client_test::check_client(co_await c.migrate(ruvia::ip_address("127.0.0.1")));
                EXPECT_EQ(co_await get_text(c, "/resumption/worker"), worker);
            }
        });
    });
    ruvia::blocking_pool blocking;
    for (int mode = 0; mode != 3; ++mode) {
        ruvia::test::run_on_loop([&](asio::io_context&, ruvia::worker_attachment&, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
            migration_relay relay(loop, server.enabled_endpoint());
            const std::string relay_url = "https://localhost:" + std::to_string(relay.port());
            auto mcfg = cfg;
            mcfg.base_url_ = relay_url;
            mcfg.connect_timeout_ = mode == 1 ? 80ms : 2s;
            mcfg.connection_limits_.max_open_ = 2;
            mcfg.connection_limits_.max_idle_multiplexed_ = 2;
            mcfg.acquire_timeout_ = 1s;
            std::exception_ptr err;
            try {
                co_await with_client(loop, mcfg, [&](ruvia::http_client& owner) -> ruvia::task<void> {
                    auto c = owner.executor();
                    ruvia::http_client_request_options wo;
                    wo.dial_host_.emplace("127.0.0.1");
                    auto warm = unwrap_client(co_await c.get("/resumption/safe").configure(std::move(wo)).send());
                    (void)co_await read_text(warm);
                    const auto direct = [&server] {
                        ruvia::http_client_request_options options;
                        options.dial_host_.emplace("127.0.0.1");
                        options.dial_port_ = ruvia::port_number(server.enabled_endpoint().port());
                        return options;
                    };
                    if (mode == 0) {
                        auto sibling = unwrap_client(co_await c.get("/resumption/safe").configure(direct()).send());
                        EXPECT_EQ(co_await read_text(sibling), "one-rtt");
                    }
                    relay.block();
                    ruvia::stop_source stop;
                    std::optional<std::error_code> outcome;
                    ruvia::task_group tasks(worker);
                    tasks.spawn([](ruvia::http_executor ex, ruvia::operation_options o, std::optional<std::error_code>& out) -> ruvia::task<void> {
                        if (const auto res = co_await ex.with_options(o).migrate(ruvia::ip_address("127.0.0.1")); !res) {
                            out = res.error().code();
                        }
                    }(c, {.timeout_ = mode == 1 ? 20ms : 5s, .stop_token_ = stop.token()}, outcome));
                    std::exception_ptr request_failure;
                    if (mode == 0) {
                        // The relay holds path validation open. A third dial
                        // must evict the direct sibling, not await migration.
                        try {
                            auto options = direct();
                            options.fresh_connection_ = true;
                            auto fresh = unwrap_client(co_await c.get("/resumption/safe").configure(std::move(options)).send());
                            EXPECT_EQ(co_await read_text(fresh), "one-rtt");
                            EXPECT_FALSE(outcome.has_value());
                        } catch (...) {
                            request_failure = std::current_exception();
                        }
                        stop.request_stop();
                    } else if (mode == 2) {
                        owner.request_stop();
                    }
                    co_await tasks.join();
                    if (request_failure) {
                        std::rethrow_exception(request_failure);
                    }
                    EXPECT_EQ(outcome, std::optional(mode == 0 ? std::make_error_code(std::errc::operation_canceled) : (mode == 2 ? ruvia::make_error_code(ruvia::http_client_errc::closing) : std::make_error_code(std::errc::timed_out))));
                });
            } catch (...) {
                err = std::current_exception();
            }
            co_await relay.shutdown();
            if (err) {
                std::rethrow_exception(err);
            }
        }, {.queue_capacity_ = 8, .blocking_pool_ = &blocking});
    }
}

TEST(Ruvia, http3_client_replays_rejected_early_data_beside_a_handshake_waiter) {
    auto& server = h3_group_server::shared();
    run_on_pool(1, [&server](ruvia::worker_ref loop) -> ruvia::task<void> {
        migration_relay relay(loop, server.enabled_endpoint());
        const auto url = "https://localhost:" + std::to_string(relay.port());
        auto cfg = server.outbound_config();
        cfg.base_url_ = url;
        cfg.dial_host_ = "127.0.0.1";
        cfg.connection_limits_.max_open_ = 1;
        cfg.request_timeout_ = 3s;
        std::exception_ptr failure;
        try {
            co_await with_client(loop, cfg, [&relay, &server](ruvia::http_client& owner) -> ruvia::task<void> {
                const auto client = owner.executor();
                for (const bool resumed : {false, true}) {
                    const auto route = co_await observe_route(client, {});
                    EXPECT_EQ(route.early_, resumed);
                    // Allow the server's post-handshake ticket to arrive and
                    // the idle owner to retire before opening another session.
                    (void)co_await ruvia::sleep_for(owner.worker(), 250ms);
                    EXPECT_EQ(client.stats().open_connections_, 0U);
                }

                // Keep the origin and dial address unchanged, but send the
                // next handshake to a listener that cannot accept the ticket.
                // Its 1-RTT stream IDs start at zero again.
                relay.redirect(server.disabled_endpoint());
                const auto fetch = [](ruvia::http_client_request request, std::string_view expected, std::uint64_t& id) -> ruvia::task<void> {
                    auto response = ruvia::http_client_test::unwrap_client(co_await std::move(request).send());
                    id = response.connection_info().id_;
                    EXPECT_EQ(co_await read_text(response), expected);
                };
                std::uint64_t replay{}, waiter{};
                ruvia::task_group requests(owner.worker());
                requests.spawn(fetch(client.get("/resumption/safe"), "one-rtt", replay));
                requests.spawn(fetch(client.get("/resumption/body").body("waiting"), "one-rtt:waiting", waiter));
                co_await requests.join();
                EXPECT_EQ(replay, waiter);
            });
        } catch (...) {
            failure = std::current_exception();
        }
        co_await relay.shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, http3_quic_version_negotiation_requires_complete_supported_versions) {
    using status = ruvia::quic_packet_version_status;
    const auto dcid = ruvia::as_bytes("client");
    const auto scid = ruvia::as_bytes("server");
    std::array<std::byte, 32> packet{};
    const std::array invalid{ruvia::quic_version_v1, std::uint32_t{0}};
    EXPECT_EQ(ruvia::write_quic_version_negotiation_packet(packet, 0, dcid, scid, invalid), 0U);
    EXPECT_EQ(packet.front(), std::byte{0});
    const std::array offered{std::uint32_t{0x1a2a3a4a}, ruvia::quic_version_v2};
    const auto n = ruvia::write_quic_version_negotiation_packet(packet, 0, dcid, scid, offered);
    ASSERT_EQ(n, 7 + dcid.size() + scid.size() + 8);
    // All seven unused bits are arbitrary. Only a nonempty list of
    // complete four-byte versions can end a Version Negotiation packet.
    packet.front() = std::byte{0x80};
    for (std::size_t cut = 0; cut <= 8; ++cut) {
        const auto header = ruvia::decode_quic_packet_version_cid(ruvia::byte_view(packet).first(n - cut), 0);
        EXPECT_EQ(header.status_, cut == 0 || cut == 4 ? status::ok : status::invalid) << cut;
    }
    packet.front() = std::byte{0x40};
    const auto short_header = ruvia::decode_quic_packet_version_cid(packet, dcid.size());
    ASSERT_EQ(short_header.status_, status::ok);
    EXPECT_EQ(short_header.dcid_.size(), dcid.size());
}

TEST(Ruvia, http3_version_negotiation_echoes_version_independent_connection_ids) {
    asio::io_context io;
    asio::ip::udp::socket socket(io, asio::ip::udp::v4());
    socket.connect(h3_group_server::shared().enabled_endpoint());
    // RFC 9000 §§6.3, 17.2.1: reserved version 0x0a0a0a0a with a DCID
    // longer than any supported version permits.
    std::array<std::byte, 1200> packet{std::byte{0xc0}, std::byte{10}, std::byte{10}, std::byte{10}, std::byte{10}, std::byte{255}};
    auto destination = std::span(packet).subspan(6, 255);
    std::ranges::fill(destination, std::byte{0x42});
    packet[261] = std::byte{8};
    auto source = std::span(packet).subspan(262, 8);
    std::ranges::fill(source, std::byte{0x13});
    std::array<std::byte, 1200> reply{};
    std::size_t received = 0;
    socket.send(asio::buffer(packet));
    socket.async_receive(asio::buffer(reply), [&received](std::error_code error, std::size_t size) {
        if (!error) {
            received = size;
        }
    });
    io.run_for(3s);
    ASSERT_GT(received, 7 + destination.size() + source.size());
    const auto header = ruvia::decode_quic_packet_version_cid(ruvia::byte_view(reply).first(received), 0);
    ASSERT_EQ(header.status_, ruvia::quic_packet_version_status::ok);
    EXPECT_EQ(header.version_, 0U);
    EXPECT_TRUE(std::ranges::equal(header.dcid_, source));
    EXPECT_TRUE(std::ranges::equal(header.scid_, destination));
}

TEST(Ruvia, http3_retry_listener_challenges_unrecognized_address_tokens) {
    const auto endpoint = h3_group_server::shared().retry_endpoint();
    for (const auto first : {std::uint8_t{0}, static_cast<std::uint8_t>(NGTCP2_CRYPTO_TOKEN_MAGIC_RETRY2)}) {
        // v1 Initial with an opaque three-byte token, including a possible
        // collision with this implementation's Retry prefix (erratum 7861).
        std::string packet(
            "\xc0\0\0\0\x01\x08"
            "abcdefgh\x08"
            "ABCDEFGH\x03",
            24);
        packet.push_back(static_cast<char>(first));
        packet.append("xy");
        const auto payload = 1200 - packet.size() - 2;
        packet.push_back(static_cast<char>(0x40 | (payload >> 8)));
        packet.push_back(static_cast<char>(payload & 0xff));
        packet.resize(1200, '\0');

        asio::io_context io;
        asio::ip::udp::socket socket(io, asio::ip::udp::v4());
        socket.connect(endpoint);
        std::array<std::byte, 1200> reply{};
        std::size_t received = 0;
        socket.send(asio::buffer(packet));
        socket.async_receive(asio::buffer(reply), [&received](std::error_code error, std::size_t size) {
            if (!error) {
                received = size;
            }
        });
        io.run_for(3s);
        ASSERT_GT(received, 0U);
        EXPECT_EQ(reply.front() & std::byte{0xf0}, std::byte{0xf0});
        const auto header = ruvia::decode_quic_packet_version_cid(ruvia::byte_view(reply).first(received), 0);
        ASSERT_EQ(header.status_, ruvia::quic_packet_version_status::ok);
        EXPECT_EQ(header.version_, ruvia::quic_version_v1);
        EXPECT_EQ(ruvia::as_chars(header.dcid_), "ABCDEFGH");
        EXPECT_NE(ruvia::as_chars(header.scid_), "abcdefgh");
    }
}

TEST(Ruvia, http3_zero_rtt_resumption_retry_and_stateless_reset_for_retired_cid) {
    auto& server = h3_group_server::shared();
    const auto early_ticket = capture_ticket(true);
    EXPECT_TRUE(early_ticket.permits_early_data());
    for (int i = 0; i < 3; ++i) {
        auto client = server.connect(true, &early_ticket, true);
        const auto resp = client.finish_response(client.start_early_request("GET", "/resumption/safe"));
        client.complete_handshake();
        EXPECT_TRUE(client.resumed() && client.early_data_attempted() && client.early_data_accepted() && resp.status_ == 200 && resp.body_ == "early");
    }
    {
        const auto b = unsafe_requests.load();
        auto client = server.connect(true, &early_ticket, true);
        EXPECT_EQ(client.finish_response(client.start_early_request("POST", "/resumption/unsafe")).status_, 425);
        client.complete_handshake();
        const auto retried = client.request("POST", "/resumption/unsafe");
        EXPECT_TRUE(retried.status_ == 200 && retried.body_ == "unsafe-one-rtt" && unsafe_requests.load() == b + 1);
    }
    {
        const auto b = unsafe_requests.load();
        auto client = server.connect(true, &early_ticket, true);
        EXPECT_EQ(client.finish_response(client.start_early_request("POST", "/resumption/unsafe", {}, "unlisted.invalid")).status_, 421);
        client.complete_handshake();
        EXPECT_EQ(unsafe_requests.load(), b);
    }
    {
        const auto plain = capture_ticket(false);
        auto client = server.connect(false, &plain, true);
        EXPECT_TRUE(!plain.permits_early_data() && client.resumed() && !client.early_data_attempted() && client.request("GET", "/resumption/safe").body_ == "one-rtt");
    }
    {
        auto client = server.connect(false, &early_ticket, true);
        const auto s = client.start_request("GET", "/resumption/safe");
        client.complete_handshake();
        const auto rej = client.finish_response(s);
        EXPECT_TRUE(!client.resumed() && client.early_data_rejected() && rej.status_ == 0 && rej.reset_error_ && client.request("GET", "/resumption/safe").body_ == "one-rtt");
    }
    // Retry + stateless reset for retired CID.
    {
        auto rc = server.connect_retry();
        EXPECT_TRUE(rc.after_retry() && rc.request("GET", "/resumption/safe").body_ == "one-rtt");
        const ngtcp2_cid scid = *ngtcp2_conn_get_dcid2(rc.native());
        const auto* params = ngtcp2_conn_get_remote_transport_params2(rc.native());
        ASSERT_TRUE(params != nullptr && params->stateless_reset_token_present != 0);
        std::array<std::uint8_t, NGTCP2_STATELESS_RESET_TOKENLEN> token{};
        std::memcpy(token.data(), params->stateless_reset_token, token.size());
        rc.close();
        asio::io_context io;
        std::array<std::uint8_t, 48> short_pkt{};
        ASSERT_EQ(RAND_bytes(short_pkt.data(), static_cast<int>(short_pkt.size())), 1);
        short_pkt[0] = static_cast<std::uint8_t>(0x40U | (short_pkt[0] & 0x3fU));
        std::memcpy(short_pkt.data() + 1, scid.data, scid.datalen);
        std::array<std::uint8_t, 128> reply{};
        for (const auto trigger : {std::size_t{22}, std::size_t{43}, short_pkt.size()}) {
            asio::ip::udp::socket probe(io, asio::ip::udp::v4());
            probe.connect(server.retry_endpoint());
            probe.non_blocking(true);
            std::size_t rsz = 0;
            for (const auto dl = std::chrono::steady_clock::now() + 3s; std::chrono::steady_clock::now() < dl;) {
                std::error_code se, re;
                (void)probe.send(asio::buffer(short_pkt, trigger), 0, se);
                rsz = probe.receive(asio::buffer(reply), 0, re);
                if (!re && rsz != 0) {
                    break;
                }
                std::this_thread::sleep_for(20ms);
            }
            ASSERT_GE(rsz, 21U);
            ASSERT_LT(rsz, trigger);
            if (trigger <= 43) {
                EXPECT_EQ(rsz, trigger - 1);
            }
            EXPECT_EQ(std::memcmp(reply.data() + rsz - NGTCP2_STATELESS_RESET_TOKENLEN, token.data(), token.size()), 0);
        }
    }
}

TEST(Ruvia, http3_outbound_concurrent_stress_and_edge_cases) {
    auto& server = h3_group_server::shared();
    auto cfg = server.outbound_config(true), rcfg = server.retry_outbound_config();
    cfg.connection_limits_.max_open_ = rcfg.connection_limits_.max_open_ = 2;
    run_on_pool(4, [&](ruvia::worker_ref loop) -> ruvia::task<void> {
        ruvia::http_client owner(loop, cfg), retry_owner(loop, rcfg);
        std::exception_ptr err;
        try {
            (void)co_await get_text(owner.executor(), "/resumption/safe");
            ruvia::task_group scope(loop);
            for (int lane = 0; lane < 4; ++lane) {
                scope.spawn([](ruvia::http_executor c, ruvia::http_executor rc, int id) -> ruvia::task<void> {
                    EXPECT_EQ(co_await get_text(c, "/resumption/retry"), "retried");
                    const std::string p("p-" + std::to_string(id));
                    auto r2 = unwrap_client(co_await c.get("/resumption/body").body(p).send());
                    const auto t2 = co_await read_text(r2);
                    EXPECT_TRUE(t2 == "early:" + p || t2 == "one-rtt:" + p);
                    EXPECT_EQ(co_await get_text(rc, "/resumption/safe"), "one-rtt");
                }(owner.executor(), retry_owner.executor(), lane));
            }
            co_await scope.join();
        } catch (...) {
            err = std::current_exception();
        }
        co_await retry_owner.shutdown();
        co_await owner.shutdown();
        if (err) {
            std::rethrow_exception(err);
        }
    });
    auto edge_cfg = server.outbound_config(false);
    edge_cfg.idle_timeout_ = 30s;
    const auto ep = server.enabled_endpoint();
    run_on_pool(1, [&](ruvia::worker_ref loop) -> ruvia::task<void> {
        asio::ip::udp::socket raw_udp(ruvia::asio_context(loop), asio::ip::udp::v4());
        std::array<std::uint8_t, 1200> zero_cid{};
        zero_cid[0] = 0xc0U;
        zero_cid[4] = 0x01U;
        std::error_code se;
        (void)raw_udp.send_to(asio::buffer(zero_cid), ep, 0, se);
        co_await with_client(loop, edge_cfg, [](ruvia::http_client& owner) -> ruvia::task<void> {
            auto c = owner.executor();
            auto up = unwrap_client(co_await c.post("/resumption/route").upload({.expectation_ = ruvia::http_client_request_expectation::continue_, .continue_timeout_ = 25ms}));
            EXPECT_TRUE((co_await up.body().write(std::string_view("chunk-a"))).has_value() && (co_await up.body().finish()).has_value());
            auto ur = unwrap_client(co_await up.response());
            EXPECT_TRUE(ur.ok() && ur.protocol_version() == ruvia::http_protocol_version::http3);
            (void)co_await read_text(ur);
            EXPECT_THROW((void)ruvia::ip_address(std::string_view("127.0.0.1\0bad", 13)), std::invalid_argument);
            const auto mismatch = co_await c.migrate(ruvia::ip_address("::1"));
            EXPECT_TRUE(!mismatch && mismatch.error().code() == ruvia::make_error_code(ruvia::http_client_errc::connect_failed) && co_await get_text(c, "/resumption/safe") == "one-rtt");
        });
    });
}

TEST(Ruvia, http3_quic_connection_options_packets_and_native_memory_budget) {
    auto client_opts = ruvia::test::quic_client_options();
    auto server_opts = ruvia::test::quic_server_options(client_opts);
    client_opts.transport_.handshake_timeout_ = client_opts.transport_.idle_timeout_ = std::nullopt;
    server_opts.transport_.handshake_timeout_ = server_opts.transport_.idle_timeout_ = std::nullopt;
    auto client_conn = ruvia::http3_quic_connection::client(client_opts);
    const auto server_conn = ruvia::http3_quic_connection::server(server_opts);
    EXPECT_FALSE(client_conn.handshake_completed() || server_conn.handshake_completed());
    EXPECT_EQ(client_conn.receive_datagram(client_opts.transport_.initial_path_, 256, {}, client_opts.transport_.initial_timestamp_).status_, ruvia::http3_quic_status::invalid_state);

    for (const auto size : {1199U, 65528U}) {
        auto bad = client_opts;
        bad.transport_.max_udp_payload_size_ = size;
        EXPECT_THROW((void)ruvia::http3_quic_connection::client(bad), std::invalid_argument);
    }
    auto bad = client_opts;
    bad.transport_.initial_max_streams_uni_ = (std::uint64_t{1} << 60) + 1;
    EXPECT_THROW((void)ruvia::http3_quic_connection::client(bad), std::invalid_argument);
    bad = client_opts;
    bad.transport_.initial_max_data_ = std::uint64_t{1} << 62;
    EXPECT_THROW((void)ruvia::http3_quic_connection::client(bad), std::invalid_argument);
    bad = client_opts;
    bad.transport_.configure_crypto_callbacks_ = server_opts.transport_.configure_crypto_callbacks_;
    EXPECT_THROW((void)ruvia::http3_quic_connection::client(bad), std::invalid_argument);
    for (const auto d : {0ns, -1ns}) {
        auto c = client_opts;
        c.transport_.handshake_timeout_ = d;
        EXPECT_THROW((void)ruvia::http3_quic_connection::client(c), std::invalid_argument);
        c = client_opts;
        c.transport_.idle_timeout_ = d;
        EXPECT_THROW((void)ruvia::http3_quic_connection::client(c), std::invalid_argument);
        auto s = server_opts;
        s.transport_.handshake_timeout_ = d;
        EXPECT_THROW((void)ruvia::http3_quic_connection::server(s), std::invalid_argument);
        s = server_opts;
        s.transport_.idle_timeout_ = d;
        EXPECT_THROW((void)ruvia::http3_quic_connection::server(s), std::invalid_argument);
    }

    // next_datagram writes Initial packet directly into caller span; decode rejects short/non-Initial.
    EXPECT_EQ(client_conn.next_datagram({}, client_opts.transport_.initial_timestamp_).status_, ruvia::http3_quic_status::invalid_state);
    std::array<std::byte, 1350> buf{};
    const auto init = client_conn.next_datagram(buf, client_opts.transport_.initial_timestamp_);
    ASSERT_EQ(init.status_, ruvia::http3_quic_status::accepted);
    EXPECT_GT(init.written_bytes_, 0U);
    EXPECT_LE(init.written_bytes_, buf.size());
    EXPECT_EQ(init.path_, client_opts.transport_.initial_path_);
    const ruvia::byte_view pkt(buf.data(), init.written_bytes_);
    const auto dec = ruvia::decode_quic_initial_packet(pkt);
    ASSERT_TRUE(dec.has_value());
    EXPECT_NE(dec->version_, 0U);
    EXPECT_EQ(dec->dcid_, client_opts.transport_.destination_connection_id_);
    EXPECT_EQ(dec->scid_, client_opts.transport_.source_connection_id_);
    EXPECT_TRUE(dec->token_.empty());
    EXPECT_FALSE(ruvia::decode_quic_initial_packet(ruvia::byte_view{}));
    EXPECT_FALSE(ruvia::decode_quic_initial_packet(pkt.subspan(0, 1199)));
    auto short_hdr = buf;
    short_hdr[0] &= std::byte{0x7f};
    EXPECT_FALSE(ruvia::decode_quic_initial_packet(ruvia::byte_view(short_hdr.data(), init.written_bytes_)));
    auto hs_hdr = buf;
    hs_hdr[0] = (hs_hdr[0] & std::byte{0xcf}) | std::byte{0x20};
    EXPECT_FALSE(ruvia::decode_quic_initial_packet(ruvia::byte_view(hs_hdr.data(), init.written_bytes_)));

    // Version Negotiation and Stateless Reset framing.
    const std::array<std::byte, 8> dcid{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8}};
    const std::array<std::byte, 4> scid{std::byte{9}, std::byte{10}, std::byte{11}, std::byte{12}};
    std::vector<std::byte> vn_in{std::byte{0xC0}, std::byte{0xDE}, std::byte{0xAD}, std::byte{0xBE}, std::byte{0xEF}, std::byte{8}};
    vn_in.insert(vn_in.end(), dcid.begin(), dcid.end());
    vn_in.push_back(std::byte{4});
    vn_in.insert(vn_in.end(), scid.begin(), scid.end());
    vn_in.resize(1200, std::byte{0});
    const auto unsup = ruvia::decode_quic_packet_version_cid(vn_in, 8);
    EXPECT_TRUE(unsup.status_ == ruvia::quic_packet_version_status::version_negotiation && unsup.version_ == 0xDEADBEEFU);

    const std::array<std::uint32_t, 1> versions{ruvia::quic_version_v1};
    std::array<std::byte, 128> vn_buf{}, sr_buf{};
    std::array<std::byte, 256> long_cid{};
    const auto vn_len = ruvia::write_quic_version_negotiation_packet(vn_buf, 0xAB, unsup.scid_, unsup.dcid_, versions);
    ASSERT_GT(vn_len, 0U);
    const auto dec_vn = ruvia::decode_quic_packet_version_cid(ruvia::byte_view(vn_buf).first(vn_len), 8);
    EXPECT_TRUE(dec_vn.status_ == ruvia::quic_packet_version_status::ok && dec_vn.version_ == 0U && std::ranges::equal(dec_vn.dcid_, scid) && std::ranges::equal(dec_vn.scid_, dcid) && ruvia::write_quic_version_negotiation_packet(vn_buf, 0, long_cid, dcid, versions) == 0U && ruvia::write_quic_version_negotiation_packet(vn_buf, 0, scid, dcid, {}) == 0U);
    vn_in[5] = std::byte{24};
    vn_in[30] = std::byte{0};
    const auto longer = ruvia::decode_quic_packet_version_cid(vn_in, 8);
    ruvia::http3_quic_stateless_reset_token token{};
    token.fill(std::byte{0xEE});
    std::array<std::byte, 64> rand_bytes{};
    rand_bytes.fill(std::byte{0x55});
    const auto sr_len = ruvia::write_http3_quic_stateless_reset(token, rand_bytes, sr_buf, 48);
    EXPECT_TRUE(longer.status_ == ruvia::quic_packet_version_status::version_negotiation && longer.dcid_.size() == 24U && sr_len > 20U && sr_len <= 48U && std::ranges::equal(ruvia::byte_view(sr_buf).subspan(sr_len - token.size(), token.size()), token));

    // Shared ngtcp2 + nghttp3 native memory budget tracking and bounds.
    std::array<std::byte, 512> params_storage{};
    const auto params_size = server_conn.encode_early_transport_parameters(params_storage);
    ASSERT_TRUE(params_size.has_value());
    const ruvia::byte_view early_params(params_storage.data(), *params_size);
    auto base = ruvia::http3_quic_connection::client(client_opts);
    const auto live_before = base.live_native_memory_bytes();
    ASSERT_TRUE(live_before > 0U && base.start_early_http3(early_params, {}) == ruvia::http3_quic_status::accepted && base.live_native_memory_bytes() > live_before);
    auto zero_budget = client_opts;
    zero_budget.transport_.memory_.max_bytes_ = 0;
    EXPECT_THROW((void)ruvia::http3_quic_connection::client(zero_budget), std::invalid_argument);
    auto tiny_budget = client_opts;
    tiny_budget.transport_.memory_.max_bytes_ = 64;
    EXPECT_THROW((void)ruvia::http3_quic_connection::client(tiny_budget), std::bad_alloc);
}

TEST(Ruvia, http3_quic_initial_length_is_bounded_by_the_packet_not_coalesced_data) {
    // v1 Initial, eight-byte DCID, empty SCID, non-minimal token length.
    const std::string prefix(
        "\xc0\0\0\0\x01\x08"
        "abcdefgh\0\x40\x03xyz",
        20);
    constexpr std::size_t datagram_size = 1200;
    const auto available = datagram_size - prefix.size() - 2;
    const auto decode = [&](std::size_t length, char first = '\xc0') {
        std::string wire = prefix;
        wire.front() = first;
        wire.push_back(static_cast<char>(0x40 | (length >> 8)));
        wire.push_back(static_cast<char>(length & 0xff));
        wire.resize(datagram_size, '\0');
        const auto initial = ruvia::decode_quic_initial_packet(ruvia::as_bytes(wire));
        return initial && ruvia::as_chars(initial->token_) == "xyz";
    };
    EXPECT_FALSE(decode(19));
    EXPECT_TRUE(decode(20));
    EXPECT_TRUE(decode(available));
    EXPECT_FALSE(decode(available + 1));
    EXPECT_FALSE(decode(available, '\x80'));
}

TEST(Ruvia, http3_quic_requests_require_an_allocated_stream_with_an_open_send_side) {
    constexpr ruvia::http_request_head_view get_request_head{.method_ = "GET", .authority_ = "example.test", .target_ = "/"};
    auto options = ruvia::test::quic_client_options();
    auto server_options = ruvia::test::quic_server_options(options);
    server_options.transport_.initial_max_streams_bidi_ = 2;
    const auto server = ruvia::http3_quic_connection::server(server_options);
    std::array<std::byte, 512> params{};
    const auto size = server.encode_early_transport_parameters(params);
    ASSERT_TRUE(size);
    auto client = ruvia::http3_quic_connection::client(options);
    ASSERT_EQ(client.start_early_http3(ruvia::byte_view(params).first(*size), {}), ruvia::http3_quic_status::accepted);
    EXPECT_EQ(client.submit_request_head(8, get_request_head), ruvia::http_submit_status::invalid_state);
    EXPECT_EQ(client.submit_priority_update(8, {}), ruvia::http_submit_status::invalid_state);
    EXPECT_EQ(client.submit_request_head(0, get_request_head), ruvia::http_submit_status::invalid_state);
    ASSERT_EQ(client.open_request_stream(), 0U);
    ASSERT_EQ(client.open_request_stream(), 4U);
    EXPECT_FALSE(client.open_request_stream());
    ASSERT_EQ(client.submit_request_head(4, get_request_head), ruvia::http_submit_status::accepted);
    client.reset_send_stream(0, ruvia::http3_error_code::request_cancelled);
    EXPECT_EQ(client.submit_request_head(0, get_request_head), ruvia::http_submit_status::invalid_state);
    EXPECT_FALSE(client.closed());
    client.reset_send_stream(2, ruvia::http3_error_code::no_error);
    EXPECT_TRUE(client.closed());
    EXPECT_EQ(client.application_error(), ruvia::http3_error_code::closed_critical_stream);
}

}  // namespace http3_quic_test
