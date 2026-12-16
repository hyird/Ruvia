#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>
#include <asio/redirect_error.hpp>
#include <asio/use_awaitable.hpp>
#include <gtest/gtest.h>
#include <ngtcp2/ngtcp2.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>

#include "http3_test_client.h"
#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/http3_quic_connection.h"
#include "ruvia/http3_quic_tls.h"
#include "ruvia/http_client.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_response.h"
#include "ruvia/quic_connection_id.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_signal.h"
#include "worker_task_fixture.h"
namespace {

using namespace std::chrono_literals;

template <typename connection_type>
concept can_borrow_http3_codec = requires(connection_type&& connection) {
    std::forward<connection_type>(connection).http3();
};

template <typename connection_type>
concept can_borrow_quic_native = requires(connection_type&& connection) {
    std::forward<connection_type>(connection).native();
};

static_assert(!can_borrow_http3_codec<ruvia::http3_quic_connection>);
static_assert(!can_borrow_http3_codec<const ruvia::http3_quic_connection>);
static_assert(!can_borrow_quic_native<ruvia::http3_quic_connection>);
static_assert(!can_borrow_quic_native<const ruvia::http3_quic_connection>);

constexpr auto stateless_reset_secret = [] {
    ruvia::quic_endpoint_secret secret{};
    std::ranges::transform(std::string_view("Ruvia-h3-test-reset-secret-01234"), secret.begin(), [](char value) {
        return static_cast<std::byte>(value);
    });
    return secret;
}();

struct quic_pair_options final {
    std::size_t max_request_streams_{ruvia::http3_quic_server_http_options{}.max_concurrent_streams_};
    std::size_t max_pending_datagram_bytes_{ruvia::http3_quic_client_options{}.max_pending_datagram_bytes_};
    ruvia::http3_quic_server_http_options http3_{};
};

// One server connection accepted from a client's first Initial packet the
// way a listener does it (RFC 9000 §7.2, §7.3), composed from the public
// QUIC-TLS adapter: a fresh random Source Connection ID, the client's chosen
// Destination Connection ID as original_destination_connection_id, its
// stateless reset token, and no active migration.
class quic_server_session final {
public:
    quic_server_session(SSL_CTX* context, const ruvia::http3_quic_path& path, std::span<const std::byte> initial, ruvia::quic_timestamp now, const quic_pair_options& options = {}) :
        tls_(ruvia::http3_quic_tls_session::server(*context)) {
        ngtcp2_pkt_hd header{};
        if (ngtcp2_accept(&header, reinterpret_cast<const std::uint8_t*>(initial.data()), initial.size()) != 0) {
            throw std::invalid_argument("datagram is not an acceptable QUIC Initial");
        }
        const auto source = ruvia::test::http3_test_random_connection_id(16);
        const auto reset_token = ruvia::make_quic_stateless_reset_token(stateless_reset_secret, source.bytes());
        if (!reset_token) {
            throw std::runtime_error("cannot derive a stateless reset token");
        }
        stateless_reset_token_ = *reset_token;
        const ruvia::quic_cid destination(std::as_bytes(std::span(header.scid.data, header.scid.datalen)));
        const ruvia::quic_cid original_destination(std::as_bytes(std::span(header.dcid.data, header.dcid.datalen)));
        connection_.emplace(ruvia::http3_quic_connection::server({
            .configure_crypto_callbacks_ = ruvia::install_http3_quic_server_crypto_callbacks,
            .owner_callbacks_ = {.get_new_connection_id_ = ruvia::test::http3_test_new_connection_id},
            .source_connection_id_ = source,
            .destination_connection_id_ = destination,
            .original_destination_connection_id_ = original_destination,
            .stateless_reset_token_ = stateless_reset_token_,
            .disable_active_migration_ = true,
            .initial_path_ = path,
            .version_ = header.version,
            .initial_timestamp_ = now,
            .initial_max_streams_bidi_ = options.max_request_streams_,
            .max_pending_datagram_bytes_ = options.max_pending_datagram_bytes_,
            .http3_ = options.http3_,
        }));
        tls_.bind(*connection_);
        tls_.bind_server_resumption(header.version, options.http3_, ruvia::http3_quic_early_data::disabled);
    }

    quic_server_session(const quic_server_session&) = delete;
    quic_server_session& operator=(const quic_server_session&) = delete;
    quic_server_session(quic_server_session&&) = delete;
    quic_server_session& operator=(quic_server_session&&) = delete;

    [[nodiscard]] ruvia::http3_quic_connection& connection() noexcept {
        return *connection_;
    }
    [[nodiscard]] const ruvia::http3_quic_stateless_reset_token& stateless_reset_token() const noexcept {
        return stateless_reset_token_;
    }
    [[nodiscard]] bool h3_selected() const noexcept {
        const unsigned char* protocol = nullptr;
        unsigned int protocol_size = 0;
        SSL_get0_alpn_selected(&tls_.native(), &protocol, &protocol_size);
        return std::string_view(reinterpret_cast<const char*>(protocol), protocol_size) == "h3";
    }

private:
    ruvia::http3_quic_stateless_reset_token stateless_reset_token_{};
    ruvia::http3_quic_tls_session tls_;
    // Destroyed first: it refers to tls_.
    std::optional<ruvia::http3_quic_connection> connection_;
};

void drain_events(ruvia::http3_quic_connection& connection, std::list<ruvia::http3_event>& events) {
    while (auto event = connection.next_event()) {
        events.push_back(std::move(*event));
    }
}

ruvia::ip_endpoint loopback_endpoint(std::uint16_t port) {
    return {ruvia::ip_address::ipv4({127, 0, 0, 1}), ruvia::port_number{port}};
}

// A client and a server connection joined by an in-memory datagram relay on
// a manually advanced clock: no sockets, no wall time, no loss.
class in_memory_h3_pair final {
public:
    explicit in_memory_h3_pair(ruvia::test::tls_identity& identity, const quic_pair_options& options = {}) :
        client_address_(loopback_endpoint(50000)),
        server_address_(loopback_endpoint(443)),
        client_path_{
            .local_ = client_address_,
            .remote_ = server_address_,
        },
        server_path_{
            .local_ = server_address_,
            .remote_ = client_address_,
        },
        client_initial_destination_(ruvia::test::http3_test_random_connection_id(18)),
        client_tls_(identity.ca_file_, "localhost") {
        client_.emplace(ruvia::http3_quic_connection::client({
            .configure_crypto_callbacks_ = ruvia::test::http3_test_configure_crypto_callbacks(ruvia::http_connection_role::client),
            .owner_callbacks_ = {.get_new_connection_id_ = ruvia::test::http3_test_new_connection_id},
            .source_connection_id_ = ruvia::test::http3_test_random_connection_id(16),
            .destination_connection_id_ = client_initial_destination_,
            .initial_path_ = client_path_,
            .initial_timestamp_ = now_,
            .max_pending_datagram_bytes_ = options.max_pending_datagram_bytes_,
            .http3_ = {.enable_h3_datagram_ = options.http3_.enable_h3_datagram_},
        }));
        client_tls_.bind(*client_);

        std::array<std::byte, 1350> initial_buffer{};
        const auto initial = client_->next_datagram(initial_buffer, now_);
        if (initial.status_ != ruvia::http3_quic_status::accepted) {
            throw std::runtime_error("client wrote no Initial");
        }
        drain_events(*client_, client_events_);
        const std::span<const std::byte> initial_bytes(initial_buffer.data(), initial.written_bytes_);
        server_.emplace(identity.context_.native_handle(), server_path_, initial_bytes, now_, options);
        last_server_receive_ = server().receive_datagram(server_path_, initial.ecn_, initial_bytes, now_).status_;
        drain_events(server(), server_events_);
    }

    in_memory_h3_pair(const in_memory_h3_pair&) = delete;
    in_memory_h3_pair& operator=(const in_memory_h3_pair&) = delete;

    // Relays datagrams both ways until neither side writes one, advancing
    // the clock by one millisecond per round.
    void exchange() {
        for (int round = 0; round < 256; ++round) {
            now_ += NGTCP2_MILLISECONDS;
            const auto moved = relay(*client_, client_events_, server(), server_path_, server_events_, last_server_receive_) + relay(server(), server_events_, *client_, client_path_, client_events_, last_client_receive_);
            if (moved == 0) {
                return;
            }
        }
        throw std::runtime_error("in-memory QUIC exchange did not settle");
    }

    [[nodiscard]] ruvia::http3_quic_connection& client() noexcept {
        return *client_;
    }
    [[nodiscard]] ruvia::http3_quic_connection& server() noexcept {
        return server_->connection();
    }
    [[nodiscard]] quic_server_session& server_session() noexcept {
        return *server_;
    }

    ruvia::ip_endpoint client_address_;
    ruvia::ip_endpoint server_address_;
    ruvia::http3_quic_path client_path_;
    ruvia::http3_quic_path server_path_;
    ruvia::quic_timestamp now_{NGTCP2_SECONDS};
    ruvia::quic_cid client_initial_destination_;
    ruvia::test::http3_test_client_tls client_tls_;
    std::optional<ruvia::http3_quic_connection> client_;
    std::optional<quic_server_session> server_;
    std::list<ruvia::http3_event> client_events_{};
    std::list<ruvia::http3_event> server_events_{};
    ruvia::http3_quic_status last_client_receive_{ruvia::http3_quic_status::accepted};
    ruvia::http3_quic_status last_server_receive_{ruvia::http3_quic_status::accepted};

private:
    std::size_t relay(ruvia::http3_quic_connection& from, std::list<ruvia::http3_event>& from_events, ruvia::http3_quic_connection& to, const ruvia::http3_quic_path& to_path, std::list<ruvia::http3_event>& to_events, ruvia::http3_quic_status& last_receive) {
        std::size_t moved = 0;
        std::array<std::byte, 1350> buffer{};
        for (;;) {
            const auto written = from.next_datagram(buffer, now_);
            drain_events(from, from_events);
            if (written.status_ != ruvia::http3_quic_status::accepted || written.written_bytes_ == 0) {
                return moved;
            }
            ++moved;
            last_receive = to.receive_datagram(to_path, written.ecn_, std::span<const std::byte>(buffer.data(), written.written_bytes_), now_).status_;
            drain_events(to, to_events);
        }
    }
};

// Removes and returns the validated request head the server published for
// `stream_id`.
std::optional<ruvia::http_stream_request_head_event> take_request_head(std::list<ruvia::http3_event>& events, ruvia::http_stream_id stream_id) {
    for (auto event = events.begin(); event != events.end(); ++event) {
        if (auto* head = event->request_head(); head != nullptr && head->stream_id() == stream_id) {
            std::optional<ruvia::http_stream_request_head_event> taken(std::move(*head));
            events.erase(event);
            return taken;
        }
    }
    return std::nullopt;
}

std::optional<ruvia::http_stream_response_head_event> take_response_head(std::list<ruvia::http3_event>& events, ruvia::http_stream_id stream_id) {
    for (auto event = events.begin(); event != events.end(); ++event) {
        if (auto* head = event->response_head(); head != nullptr && head->stream_id() == stream_id) {
            std::optional<ruvia::http_stream_response_head_event> taken(std::move(*head));
            events.erase(event);
            return taken;
        }
    }
    return std::nullopt;
}

std::optional<std::string_view> field(const ruvia::http_stream_response_head_event& event, std::string_view name) {
    for (const auto& entry : event.head().headers()) {
        if (entry.name() == name) {
            return entry.value();
        }
    }
    return std::nullopt;
}

// Takes the DATA of `stream_id` and returns its receive credit at once.
std::string take_body(std::list<ruvia::http3_event>& events, ruvia::http_stream_id stream_id) {
    std::string body{};
    for (auto& event : events) {
        if (auto* data = event.data(); data != nullptr && data->stream_id() == stream_id) {
            body.append(data->text());
            (void)std::move(*data).take_credit();
        }
    }
    return body;
}

bool stream_ended(const std::list<ruvia::http3_event>& events, ruvia::http_stream_id stream_id) {
    return std::any_of(events.begin(), events.end(), [stream_id](const ruvia::http3_event& event) {
        const auto* end = event.message_end();
        return end != nullptr && end->stream_id() == stream_id;
    });
}

std::vector<std::optional<ruvia::http_stream_id>> goaway_ids(const std::list<ruvia::http3_event>& events) {
    std::vector<std::optional<ruvia::http_stream_id>> ids{};
    for (const auto& event : events) {
        if (const auto* goaway = event.goaway()) {
            ids.push_back(goaway->id());
        }
    }
    return ids;
}

// Submits a buffered response through the server mapping: head, the whole
// body as DATA within the output budget, then the end of the stream.
bool submit_buffered_response(ruvia::http3_connection& codec, ruvia::http_stream_id stream_id, ruvia::http_known_method method, const ruvia::http_response& response) {
    const auto plan = ruvia::plan_buffered_http_response_write(method, response);
    const auto head = codec.submit_response_head(stream_id, response, plan, std::time_t{1'700'000'000});
    if (!head) {
        return false;
    }
    if (plan.send_body()) {
        const auto submitted = codec.submit_data(stream_id, response.body());
        if (submitted.status_ != ruvia::http_data_submit_status::complete) {
            return false;
        }
        return codec.finish_stream(stream_id) == ruvia::http_finish_status::accepted;
    }
    return true;
}

struct served_get final {
    bool request_parsed_{false};
    bool response_submitted_{false};
    std::optional<ruvia::http_stream_response_head_event> response_head_;
    std::string response_body_{};
    bool response_ended_{false};
};

// Client GET on a fresh request stream, answered by the server through
// http_stream_request_head_event and the buffered response mapping.
served_get serve_get(in_memory_h3_pair& pair, ruvia::http_stream_id stream_id, std::string_view path, std::string_view body) {
    served_get result;
    const ruvia::http_request_head_view request_head{.authority_ = "localhost", .target_ = path};
    if (pair.client().http3().submit_request_head(stream_id, request_head) != ruvia::http_submit_status::accepted) {
        return result;
    }
    pair.exchange();

    const auto head = take_request_head(pair.server_events_, stream_id);
    if (!head) {
        return result;
    }
    const auto request = head->build_request();
    result.request_parsed_ = head->method() == "GET" && head->path() == path && head->authority() == "localhost" && head->stream_ended() && request.protocol_version() == ruvia::http_protocol_version::http3 && request.path() == path;

    ruvia::http_response response;
    response.header("x-served-by", "ruvia-http3");
    response.body(body);
    result.response_submitted_ = submit_buffered_response(pair.server().http3(), stream_id, ruvia::http_known_method::get, response);
    pair.exchange();

    if (auto response_head = take_response_head(pair.client_events_, stream_id)) {
        result.response_head_.emplace(std::move(*response_head));
    }
    result.response_body_ = take_body(pair.client_events_, stream_id);
    result.response_ended_ = stream_ended(pair.client_events_, stream_id);
    return result;
}

}  // namespace

TEST(Ruvia, http3_ngtcp2_openssl_client_emits_a_real_quic_initial_packet) {
    using ssl_context_ptr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;

    ssl_context_ptr context(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
    EXPECT_TRUE(context != nullptr);
    if (!context) {
        return;
    }
    auto tls = ruvia::http3_quic_tls_session::client(*context, "localhost");

    const ruvia::http3_quic_path path{
        .local_ = loopback_endpoint(44300),
        .remote_ = loopback_endpoint(443),
    };

    constexpr std::array<std::uint8_t, 8> source_id{0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17};
    constexpr std::array<std::uint8_t, 8> destination_id{0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27};
    const ruvia::quic_cid source_connection_id(std::as_bytes(std::span(source_id)));
    const ruvia::quic_cid destination_connection_id(std::as_bytes(std::span(destination_id)));

    constexpr ruvia::quic_timestamp timestamp = NGTCP2_SECONDS;
    auto connection = ruvia::http3_quic_connection::client({
        .configure_crypto_callbacks_ = ruvia::install_http3_quic_client_crypto_callbacks,
        .owner_callbacks_ = {.get_new_connection_id_ = ruvia::test::http3_test_new_connection_id},
        .source_connection_id_ = source_connection_id,
        .destination_connection_id_ = destination_connection_id,
        .initial_path_ = path,
        .initial_timestamp_ = timestamp,
    });
    tls.bind(connection);

    std::array<std::byte, 1350> buffer{};
    const auto result = connection.next_datagram(buffer, timestamp);
    EXPECT_TRUE(result.status_ == ruvia::http3_quic_status::accepted);
    EXPECT_TRUE(result.written_bytes_ >= 1200);
    EXPECT_EQ(result.path_, path);
    EXPECT_TRUE(connection.expiry() > timestamp);
}

TEST(Ruvia, http3_quic_server_accepts_a_client_initial_and_serves_a_request_in_memory) {
    ruvia::test::tls_identity identity("localhost");
    ruvia::configure_http3_server_tls_context(*identity.context_.native_handle(), ruvia::http3_quic_early_data::disabled);
    in_memory_h3_pair pair(identity);
    pair.exchange();

    EXPECT_TRUE(pair.last_server_receive_ == ruvia::http3_quic_status::accepted);
    EXPECT_TRUE(pair.last_client_receive_ == ruvia::http3_quic_status::accepted);
    EXPECT_TRUE(pair.client().handshake_completed());
    EXPECT_TRUE(pair.server().handshake_completed());
    EXPECT_TRUE(pair.client_tls_.verify_result() == X509_V_OK);
    EXPECT_TRUE(pair.client_tls_.h3_selected());
    EXPECT_TRUE(pair.server_session().h3_selected());

    // The server's transport parameters, as the client received them.
    const auto* parameters = ngtcp2_conn_get_remote_transport_params2(pair.client().native());
    EXPECT_TRUE(parameters != nullptr);
    if (parameters != nullptr) {
        EXPECT_TRUE(parameters->disable_active_migration == 1);
        EXPECT_TRUE(parameters->original_dcid_present == 1);
        const ruvia::quic_cid received_odcid(std::as_bytes(std::span(parameters->original_dcid.data, parameters->original_dcid.datalen)));
        EXPECT_EQ(received_odcid, pair.client_initial_destination_);
        EXPECT_TRUE(parameters->stateless_reset_token_present == 1);
        const auto& token = pair.server_session().stateless_reset_token();
        EXPECT_TRUE(std::ranges::equal(token, std::as_bytes(std::span(parameters->stateless_reset_token))));
    }

    EXPECT_TRUE(pair.client().start_http3() == ruvia::http3_quic_status::accepted);
    EXPECT_TRUE(pair.server().start_http3() == ruvia::http3_quic_status::accepted);
    pair.exchange();
    const auto stream_id = pair.client().open_request_stream();
    EXPECT_TRUE(stream_id == ruvia::http_stream_id{0});
    if (!stream_id) {
        return;
    }

    constexpr std::string_view body = "hello over http/3";
    auto served = serve_get(pair, *stream_id, "/hello", body);
    EXPECT_TRUE(served.request_parsed_);
    EXPECT_TRUE(served.response_submitted_);
    EXPECT_TRUE(served.response_head_.has_value());
    if (served.response_head_) {
        EXPECT_TRUE(served.response_head_->head().status() == ruvia::http_status::ok);
        EXPECT_TRUE(field(*served.response_head_, "content-length") == std::string(std::to_string(body.size())));
        EXPECT_TRUE(field(*served.response_head_, "x-served-by") == std::string_view("ruvia-http3"));
        EXPECT_TRUE(field(*served.response_head_, "date").has_value());
    }
    EXPECT_TRUE(served.response_body_ == body);
    EXPECT_TRUE(served.response_ended_);
    const auto retained = std::ranges::find_if(pair.client_events_, [](const auto& event) {
        return event.data() != nullptr;
    });
    ASSERT_NE(retained, pair.client_events_.end());
    ASSERT_TRUE(retained->data()->owns_bytes());
    const auto next_stream = pair.client().open_request_stream();
    ASSERT_TRUE(next_stream.has_value());
    EXPECT_EQ(serve_get(pair, *next_stream, "/again", "different payload").response_body_, "different payload");
    EXPECT_EQ(retained->data()->text(), body);
    EXPECT_TRUE(!pair.client().closed());
    EXPECT_TRUE(!pair.server().closed());
}

TEST(Ruvia, http3_quic_datagram_backpressure_preserves_boundaries_and_releases_capacity) {
    using status = ruvia::http3_quic_status;
    ruvia::test::tls_identity identity("localhost");
    ruvia::configure_http3_server_tls_context(*identity.context_.native_handle(), ruvia::http3_quic_early_data::disabled);
    constexpr std::size_t pending_bytes = 128;
    in_memory_h3_pair pair(identity, {.max_pending_datagram_bytes_ = pending_bytes, .http3_ = {.enable_h3_datagram_ = true}});
    pair.exchange();
    auto& client = pair.client();
    ASSERT_EQ(client.start_http3(), status::accepted);
    ASSERT_EQ(pair.server().start_http3(), status::accepted);
    pair.exchange();
    const auto id = client.open_request_stream();
    ASSERT_TRUE(id);
    ASSERT_EQ(client.http3().submit_request_head(*id, {.method_ = "CONNECT", .authority_ = "localhost:443"}), ruvia::http_submit_status::accepted);
    pair.exchange();
    ASSERT_TRUE(take_request_head(pair.server_events_, *id));
    const auto maximum = client.max_datagram_payload_size(*id);
    ASSERT_GT(maximum, 0U);
    std::string packet(maximum + 1, 'x');
    EXPECT_EQ(client.submit_datagram(*id, ruvia::as_bytes(packet)), status::invalid_state);

    // The first burst leaves the FIFO off its starting position. An empty
    // datagram is a packet in its own right, including at the count limit.
    for (const unsigned count : {3U, 64U}) {
        pair.server_events_.clear();
        for (unsigned i = 0; i < count; ++i) {
            packet.assign(i == 0 ? 0U : 1U, static_cast<char>(i));
            ASSERT_EQ(client.submit_datagram(*id, ruvia::as_bytes(packet)), status::accepted);
        }
        if (count == 64) {
            EXPECT_EQ(client.submit_datagram(*id, {}), status::would_block);
        }
        pair.exchange();
        unsigned received = 0;
        for (const auto& event : pair.server_events_) {
            if (const auto* datagram = event.datagram()) {
                EXPECT_EQ(datagram->stream_id(), *id);
                EXPECT_EQ(datagram->text(), std::string(received == 0 ? 0U : 1U, static_cast<char>(received)));
                ++received;
            }
        }
        EXPECT_EQ(received, count);
    }

    // The byte limit includes the Quarter Stream ID even for empty packets.
    packet.assign(pending_bytes - 1, 'x');
    ASSERT_EQ(client.submit_datagram(*id, ruvia::as_bytes(packet)), status::accepted);
    EXPECT_EQ(client.submit_datagram(*id, {}), status::would_block);
    client.reset_stream(*id, ruvia::http3_error_code::request_cancelled);
    EXPECT_EQ(client.max_datagram_payload_size(*id), 0U);
    pair.server_events_.clear();
    pair.exchange();
    EXPECT_FALSE(std::ranges::any_of(pair.server_events_, [](const auto& event) {
        return event.datagram() != nullptr;
    }));
    const auto next = client.open_request_stream();
    ASSERT_TRUE(next);
    ASSERT_EQ(client.http3().submit_request_head(*next, {.authority_ = "localhost"}), ruvia::http_submit_status::accepted);
    EXPECT_EQ(client.submit_datagram(*next, ruvia::as_bytes(packet)), status::accepted);
}

TEST(Ruvia, http3_quic_initial_request_credit_is_independent_of_http_concurrency) {
    ruvia::test::tls_identity identity("localhost");
    ruvia::configure_http3_server_tls_context(*identity.context_.native_handle(), ruvia::http3_quic_early_data::disabled);
    for (const std::size_t initial : {0U, 1U}) {
        SCOPED_TRACE(initial);
        in_memory_h3_pair pair(identity, {.max_request_streams_ = initial});
        pair.exchange();
        ASSERT_EQ(pair.client().start_http3(), ruvia::http3_quic_status::accepted);
        ASSERT_EQ(pair.server().start_http3(), ruvia::http3_quic_status::accepted);
        pair.exchange();
        if (initial == 0) {
            EXPECT_FALSE(pair.client().open_request_stream());
            ngtcp2_conn_extend_max_streams_bidi(pair.server().native(), 1);
            pair.exchange();
        }

        const auto stream = pair.client().open_request_stream();
        ASSERT_EQ(stream, ruvia::http_stream_id{0});
        EXPECT_FALSE(pair.client().open_request_stream());
        const auto served = serve_get(pair, *stream, "/limited", "admitted");
        EXPECT_TRUE(served.request_parsed_);
        EXPECT_TRUE(served.response_submitted_);
        EXPECT_EQ(served.response_body_, "admitted");
        EXPECT_TRUE(served.response_ended_);
    }
}

TEST(Ruvia, http3_quic_server_drains_with_goaway_then_closes_the_connection_gracefully) {
    ruvia::test::tls_identity identity("localhost");
    ruvia::configure_http3_server_tls_context(*identity.context_.native_handle(), ruvia::http3_quic_early_data::disabled);
    in_memory_h3_pair pair(identity);
    pair.exchange();
    EXPECT_TRUE(pair.client().start_http3() == ruvia::http3_quic_status::accepted);
    EXPECT_TRUE(pair.server().start_http3() == ruvia::http3_quic_status::accepted);
    pair.exchange();
    const auto stream_id = pair.client().open_request_stream();
    EXPECT_TRUE(stream_id.has_value());
    if (!stream_id) {
        return;
    }
    const auto served = serve_get(pair, *stream_id, "/before-drain", "admitted");
    EXPECT_TRUE(served.response_ended_);
    EXPECT_TRUE(served.response_body_ == "admitted");

    // RFC 9114 §5.2: a shutdown notice first, the final GOAWAY a round trip
    // later naming the first request stream that was not processed.
    EXPECT_TRUE(pair.server().http3().begin_drain() == ruvia::http_submit_status::accepted);
    pair.exchange();
    EXPECT_TRUE(goaway_ids(pair.client_events_) == (std::vector<std::optional<ruvia::http_stream_id>>{std::nullopt}));
    EXPECT_TRUE(pair.server().http3().finish_drain() == ruvia::http_submit_status::accepted);
    pair.exchange();
    EXPECT_TRUE(pair.server().http3().drain_final());
    EXPECT_TRUE(goaway_ids(pair.client_events_) == (std::vector<std::optional<ruvia::http_stream_id>>{std::nullopt, *stream_id + 4}));

    pair.server().close(ruvia::http3_error_code::no_error);
    std::array<std::byte, 1350> close_buffer{};
    const auto written = pair.server().next_datagram(close_buffer, pair.now_);
    EXPECT_TRUE(written.status_ == ruvia::http3_quic_status::accepted);
    EXPECT_TRUE(written.written_bytes_ > 0);
    EXPECT_TRUE(pair.server().closed());
    drain_events(pair.server(), pair.server_events_);

    const auto received = pair.client().receive_datagram(pair.client_path_, written.ecn_, std::span<const std::byte>(close_buffer.data(), written.written_bytes_), pair.now_);
    drain_events(pair.client(), pair.client_events_);
    EXPECT_TRUE(received.status_ == ruvia::http3_quic_status::closed);
    EXPECT_EQ(received.application_error_code_, std::optional(ruvia::http3_error_code::no_error));
    EXPECT_FALSE(received.transport_error_code_.has_value());
    EXPECT_TRUE(pair.client().closed());
    // The peer's CONNECTION_CLOSE carried H3_NO_ERROR (RFC 9114 §5.2).
    EXPECT_EQ(pair.client().application_error(), std::optional(ruvia::http3_error_code::no_error));
    EXPECT_FALSE(pair.client().transport_error().has_value());
    EXPECT_EQ(pair.server().application_error(), std::optional(ruvia::http3_error_code::no_error));

    // The CONNECTION_CLOSE is written once; the closing period sends nothing.
    std::array<std::byte, 1350> after_buffer{};
    const auto after_close = pair.server().next_datagram(after_buffer, pair.now_);
    EXPECT_TRUE(after_close.status_ == ruvia::http3_quic_status::closed);
    EXPECT_EQ(after_close.written_bytes_, std::size_t{0});
}

TEST(Ruvia, http3_quic_returned_stream_credit_does_not_reopen_admission_after_goaway) {
    ruvia::test::tls_identity identity("localhost");
    ruvia::configure_http3_server_tls_context(*identity.context_.native_handle(), ruvia::http3_quic_early_data::disabled);
    in_memory_h3_pair pair(identity, {.max_request_streams_ = 1, .http3_ = {.max_concurrent_streams_ = 1}});
    pair.exchange();
    ASSERT_EQ(pair.client().start_http3(), ruvia::http3_quic_status::accepted);
    ASSERT_EQ(pair.server().start_http3(), ruvia::http3_quic_status::accepted);
    pair.exchange();

    const auto id = pair.client().open_request_stream();
    ASSERT_TRUE(id.has_value());
    ASSERT_EQ(pair.client().http3().submit_request_head(*id, {.authority_ = "localhost", .target_ = "/in-flight"}), ruvia::http_submit_status::accepted);
    pair.exchange();
    ASSERT_TRUE(take_request_head(pair.server_events_, *id).has_value());
    EXPECT_FALSE(pair.client().open_request_stream());

    ruvia::http_response response;
    response.body("admitted");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    auto& server = pair.server().http3();
    ASSERT_TRUE(server.submit_response_head(*id, response, plan).has_value());
    pair.exchange();
    ASSERT_TRUE(take_response_head(pair.client_events_, *id).has_value());
    ASSERT_FALSE(stream_ended(pair.client_events_, *id));
    ASSERT_EQ(server.begin_drain(), ruvia::http_submit_status::accepted);
    pair.exchange();
    ASSERT_EQ(goaway_ids(pair.client_events_), (std::vector<std::optional<ruvia::http_stream_id>>{std::nullopt}));

    ASSERT_EQ(server.submit_data(*id, response.body()).consumed_bytes_, response.body().size());
    ASSERT_EQ(server.finish_stream(*id), ruvia::http_finish_status::accepted);
    pair.exchange();
    EXPECT_EQ(take_body(pair.client_events_, *id), "admitted");
    ASSERT_TRUE(stream_ended(pair.client_events_, *id));

    // Let QUIC acknowledge the FIN and advertise the replacement stream.
    pair.now_ += 50 * NGTCP2_MILLISECONDS;
    pair.exchange();
    ASSERT_EQ(ngtcp2_conn_get_streams_bidi_left2(pair.client().native()), 1U);
    EXPECT_FALSE(pair.client().open_request_stream());
}

// RFC 9000 §7.4.1: a client remembers the server's transport parameters with
// its session ticket only once they are authenticated, and a later
// connection restores them for 0-RTT. current_path() reports the addresses
// the connection sends on (RFC 9000 §9).
TEST(Ruvia, http3_quic_client_encodes_early_transport_parameters_after_the_handshake) {
    ruvia::test::tls_identity identity("localhost");
    ruvia::configure_http3_server_tls_context(*identity.context_.native_handle(), ruvia::http3_quic_early_data::disabled);
    in_memory_h3_pair pair(identity);
    std::array<std::byte, 512> parameters{};
    EXPECT_FALSE(pair.client().handshake_completed());
    EXPECT_FALSE(pair.client().encode_early_transport_parameters(parameters).has_value());

    const auto client_path = pair.client().current_path();
    EXPECT_EQ(client_path.local_, pair.client_address_);
    EXPECT_EQ(client_path.remote_, pair.server_address_);
    const auto server_path = pair.server().current_path();
    EXPECT_EQ(server_path.local_, pair.server_address_);
    EXPECT_EQ(server_path.remote_, pair.client_address_);

    pair.exchange();
    ASSERT_TRUE(pair.client().handshake_completed());
    EXPECT_FALSE(pair.client().early_data_rejected());
    ASSERT_EQ(pair.client().start_http3(), ruvia::http3_quic_status::accepted);
    ASSERT_EQ(pair.server().start_http3(), ruvia::http3_quic_status::accepted);
    pair.exchange();
    const auto settings = pair.client().http3().peer_settings();
    ASSERT_TRUE(settings.has_value());

    const auto size = pair.client().encode_early_transport_parameters(parameters);
    ASSERT_TRUE(size.has_value());
    ASSERT_GT(*size, std::size_t{0});
    // A buffer one byte short holds nothing.
    EXPECT_FALSE(pair.client().encode_early_transport_parameters(std::span(parameters.data(), *size - 1)).has_value());
    const auto again = pair.client().encode_early_transport_parameters(parameters);
    EXPECT_EQ(again, size);
    EXPECT_EQ(pair.client().current_path().local_, pair.client_address_);

    // A new connection to the same server restores them before 0-RTT.
    auto resumed = ruvia::http3_quic_connection::client({
        .configure_crypto_callbacks_ = ruvia::test::http3_test_configure_crypto_callbacks(ruvia::http_connection_role::client),
        .owner_callbacks_ = {.get_new_connection_id_ = ruvia::test::http3_test_new_connection_id},
        .source_connection_id_ = ruvia::test::http3_test_random_connection_id(16),
        .destination_connection_id_ = ruvia::test::http3_test_random_connection_id(18),
        .initial_path_ = pair.client_path_,
        .initial_timestamp_ = pair.now_,
    });
    EXPECT_EQ(resumed.start_early_http3(std::span<const std::byte>(parameters.data(), *size), *settings), ruvia::http3_quic_status::accepted);
    EXPECT_TRUE(resumed.http3_started());
    EXPECT_FALSE(resumed.early_data_rejected());
}

namespace {

// A one-connection HTTP/3 server on a real loopback UDP socket, built from the
// same server path as the in-memory tests and run on its own thread. Routes:
// GET /hello, POST /echo (the request content back), GET /response-budget
// (a gzip response held open until the client stops it) and GET /shutdown,
// which answers and then drains (GOAWAY notice, final GOAWAY a round trip later)
// and closes with H3_NO_ERROR once every admitted stream has closed. The
// thread ends when its connection closes, on stop, or after a bounded
// lifetime.
class udp_h3_test_server final {
public:
    udp_h3_test_server(SSL_CTX* context, asio::ip::udp::endpoint endpoint) :
        context_(context),
        endpoint_(endpoint),
        socket_(io_) {
        // Bound before the client can send, so its Initial is never refused.
        socket_.open(endpoint_.protocol());
#if !defined(_WIN32)
        socket_.set_option(asio::socket_base::reuse_address(true));
        const int enabled = 1;
        if (::setsockopt(socket_.native_handle(), SOL_SOCKET, SO_REUSEPORT, &enabled, sizeof(enabled)) != 0) {
            throw std::system_error(errno, asio::system_category(), "cannot share the reserved UDP port");
        }
#endif
        socket_.bind(endpoint_);
        socket_.non_blocking(true);
        thread_ = std::thread([this] {
            try {
                serve();
            } catch (const std::exception& error) {
                failure_ = error.what();
            }
        });
    }

    ~udp_h3_test_server() {
        stop_ = true;
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    udp_h3_test_server(const udp_h3_test_server&) = delete;
    udp_h3_test_server& operator=(const udp_h3_test_server&) = delete;

    // Waits for the server thread; returns its failure, empty when none.
    [[nodiscard]] std::string join() {
        if (thread_.joinable()) {
            thread_.join();
        }
        return std::string(failure_);
    }

    [[nodiscard]] std::optional<ruvia::http3_error_code> wait_for_response_stop() {
        auto stop = response_stop_.get_future();
        if (stop.wait_for(2s) != std::future_status::ready) {
            return std::nullopt;
        }
        return stop.get();
    }

private:
    struct served_stream final {
        std::optional<ruvia::http_stream_request_head_event> head_;
        std::string request_body_{};
        std::string response_body_{};
        std::size_t response_offset_{0};
        bool responding_{false};
        bool finished_{false};
    };

    [[nodiscard]] static ngtcp2_tstamp timestamp() noexcept {
        return static_cast<ngtcp2_tstamp>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    [[nodiscard]] ruvia::http3_quic_path path() const noexcept {
        return {
            .local_ = ruvia::to_ip_endpoint(endpoint_),
            .remote_ = ruvia::to_ip_endpoint(peer_),
        };
    }

    void serve() {
        const auto deadline = std::chrono::steady_clock::now() + 30s;
        while (!stop_ && std::chrono::steady_clock::now() < deadline) {
            auto wake = std::chrono::steady_clock::now() + 20ms;
            if (session_) {
                const auto expiry = session_->connection().expiry();
                if (expiry < static_cast<ngtcp2_tstamp>((std::numeric_limits<std::int64_t>::max)())) {
                    wake = (std::min)(wake, std::chrono::steady_clock::time_point(std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(static_cast<std::int64_t>(expiry)))));
                }
            }
            socket_.async_wait(asio::socket_base::wait_read, [](const std::error_code&) {});
            io_.restart();
            io_.run_until(wake);
            socket_.cancel();
            io_.restart();
            io_.run();

            const bool received = receive_available();
            if (!session_) {
                continue;
            }
            auto& connection = session_->connection();
            if (!connection.closed() && timestamp() >= connection.expiry()) {
                static_cast<void>(connection.expire_timers(timestamp()));
                drain_events();
            }
            if (!connection.closed()) {
                continue_responses();
                advance_drain(received);
            }
            flush();
            if (connection.closed()) {
                return;
            }
        }
    }

    bool receive_available() {
        bool received = false;
        for (;;) {
            asio::ip::udp::endpoint sender;
            std::error_code error;
            const auto size = socket_.receive_from(asio::buffer(input_), sender, 0, error);
            if (error == asio::error::would_block || error == asio::error::try_again) {
                return received;
            }
            if (error) {
                // ICMP errors for a previous send surface here on some
                // platforms; they carry no datagram.
                continue;
            }
            const std::span<const std::byte> bytes(input_.data(), size);
            if (!session_) {
                peer_ = sender;
                try {
                    session_.emplace(context_, path(), bytes, timestamp());
                } catch (const std::invalid_argument&) {
                    continue;
                }
            } else if (sender != peer_) {
                continue;
            }
            if (session_->connection().closed()) {
                continue;
            }
            received = true;
            static_cast<void>(session_->connection().receive_datagram(path(), NGTCP2_ECN_NOT_ECT, bytes, timestamp()));
            drain_events();
        }
    }

    void flush() {
        auto& connection = session_->connection();
        for (;;) {
            std::array<std::byte, 1350> buffer{};
            const auto result = connection.next_datagram(buffer, timestamp());
            drain_events();
            if (result.status_ != ruvia::http3_quic_status::accepted || result.written_bytes_ == 0) {
                if (drain_notice_pending_flush_) {
                    drain_notice_pending_flush_ = false;
                    drain_notice_sent_ = true;
                }
                return;
            }
            std::error_code error;
            socket_.send_to(asio::buffer(buffer.data(), result.written_bytes_), peer_, 0, error);
        }
    }

    void drain_events() {
        auto& connection = session_->connection();
        // A single receive batch can complete the handshake and deliver the
        // first request. Bind QPACK before handling its response, not after
        // receive_available() has drained the socket.
        if (!connection.closed() && !connection.http3_started() && connection.handshake_completed()) {
            if (connection.start_http3() != ruvia::http3_quic_status::accepted) {
                throw std::runtime_error("server cannot start HTTP/3");
            }
        }
        // The connection itself resets a malformed request (RFC 9114
        // §4.1.2); only validated heads arrive here.
        while (auto event = connection.next_event()) {
            if (auto* request = event->request_head()) {
                const auto stream_id = request->stream_id();
                auto& stream = streams_[stream_id];
                if (stream.head_) {
                    continue;
                }
                stream.head_.emplace(std::move(*request));
                if (stream.head_->stream_ended()) {
                    respond(stream_id, stream);
                }
            } else if (const auto* data = event->data()) {
                // The event's credit returns as it is destroyed.
                if (const auto found = streams_.find(data->stream_id()); found != streams_.end()) {
                    found->second.request_body_.append(data->text());
                }
            } else if (const auto* end = event->message_end()) {
                if (const auto found = streams_.find(end->stream_id()); found != streams_.end() && !found->second.responding_) {
                    respond(end->stream_id(), found->second);
                }
            } else if (const auto* action = event->transport_action(); action && action->origin() == ruvia::http3_transport_action_origin::peer && action->action() == ruvia::http3_transport_action::stop_sending) {
                if (const auto found = streams_.find(action->stream_id()); found != streams_.end() && found->second.head_->path() == "/response-budget") {
                    response_stop_.set_value(action->error());
                }
            } else if (const auto* closed = event->stream_closed()) {
                streams_.erase(closed->stream_id());
            }
        }
    }

    void respond(ruvia::http_stream_id stream_id, served_stream& stream) {
        const auto method = stream.head_->method();
        const auto target = stream.head_->path();
        if (method == "POST" && target == "/drain-interrupted") {
            // Admit the request and leave its response pending when the
            // draining connection reaches its close deadline.
            stream.responding_ = true;
            stream.finished_ = true;
            drain_requested_ = true;
            close_after_goaway_ = true;
            return;
        }
        ruvia::http_response response;
        response.header("x-request-method", method);
        if (method == "GET" && target == "/hello") {
            stream.response_body_ = "hello over http/3";
        } else if (method == "POST" && target == "/echo") {
            stream.response_body_ = std::move(stream.request_body_);
        } else if (method == "GET" && target == "/response-budget") {
            response.header("content-encoding", "gzip");
            stream.response_body_ = ruvia::encode_http_content(ruvia::http_content_coding::gzip, std::string(128, 'a')).value();
        } else if (method == "GET" && target == "/shutdown") {
            stream.response_body_ = "draining";
            drain_requested_ = true;
        } else {
            response.status(ruvia::http_status::not_found);
        }
        response.body(stream.response_body_);
        const auto known_method = method == "POST" ? ruvia::http_known_method::post : ruvia::http_known_method::get;
        const auto plan = ruvia::plan_buffered_http_response_write(known_method, response);
        const auto head = session_->connection().http3().submit_response_head(stream_id, response, plan);
        if (!head) {
            throw std::runtime_error("server cannot submit a response head");
        }
        stream.responding_ = true;
        stream.finished_ = !plan.send_body();
    }

    // Submits response content as the per-stream output budget frees up.
    void continue_responses() {
        auto& codec = session_->connection().http3();
        for (auto& [stream_id, stream] : streams_) {
            if (!stream.responding_ || stream.finished_) {
                continue;
            }
            while (stream.response_offset_ < stream.response_body_.size()) {
                const auto submitted = codec.submit_data(stream_id, std::string_view(stream.response_body_).substr(stream.response_offset_));
                stream.response_offset_ += submitted.consumed_bytes_;
                if (submitted.status_ != ruvia::http_data_submit_status::complete) {
                    break;
                }
            }
            if (stream.response_offset_ == stream.response_body_.size()) {
                if (stream.head_->path() != "/response-budget" && codec.finish_stream(stream_id) != ruvia::http_finish_status::accepted) {
                    throw std::runtime_error("server cannot finish a response");
                }
                stream.finished_ = true;
            }
        }
    }

    void advance_drain(bool received) {
        auto& connection = session_->connection();
        auto& codec = connection.http3();
        if (drain_requested_ && !drain_begun_) {
            if (codec.begin_drain() != ruvia::http_submit_status::accepted) {
                throw std::runtime_error("server cannot begin draining");
            }
            drain_begun_ = true;
            drain_notice_pending_flush_ = true;
        } else if (drain_notice_sent_ && received && !codec.drain_final()) {
            // The peer has answered since the notice left: a round trip.
            if (codec.finish_drain() != ruvia::http_submit_status::accepted) {
                throw std::runtime_error("server cannot finish draining");
            }
        } else if (codec.drain_final() && (codec.drained() || close_after_goaway_)) {
            connection.close(ruvia::http3_error_code::no_error);
        }
    }

    SSL_CTX* context_;
    asio::ip::udp::endpoint endpoint_;
    asio::ip::udp::endpoint peer_;
    asio::io_context io_;
    asio::ip::udp::socket socket_;
    std::vector<std::byte> input_ = std::vector<std::byte>(64 * 1024);
    std::optional<quic_server_session> session_;
    std::map<ruvia::http_stream_id, served_stream> streams_{};
    bool drain_requested_{false};
    bool drain_begun_{false};
    bool drain_notice_pending_flush_{false};
    bool drain_notice_sent_{false};
    bool close_after_goaway_{false};
    std::promise<ruvia::http3_error_code> response_stop_;
    std::atomic<bool> stop_{false};
    std::string failure_{};
    // Started last: every member above is ready before the thread runs.
    std::thread thread_;
};

}  // namespace

TEST(Ruvia, http3_test_client_exchanges_requests_with_a_udp_loopback_server) {
    asio::io_context io;
    ruvia::test::udp_port_reservation reservation(io);
    ruvia::test::tls_identity identity("localhost");
    ruvia::configure_http3_server_tls_context(*identity.context_.native_handle(), ruvia::http3_quic_early_data::disabled);
    udp_h3_test_server server(identity.context_.native_handle(), reservation.endpoint());

    {
        ruvia::test::http3_test_client client(reservation.endpoint(), identity.ca_file_, "localhost", 5s);
        const auto* parameters = ngtcp2_conn_get_remote_transport_params2(client.native());
        EXPECT_TRUE(parameters != nullptr && parameters->disable_active_migration == 1);

        const auto hello = client.request("GET", "/hello");
        EXPECT_TRUE(hello.status_ == 200);
        EXPECT_TRUE(hello.body_ == "hello over http/3");
        EXPECT_TRUE(hello.header("Content-Length") == std::string("17"));
        EXPECT_TRUE(hello.header("x-request-method") == std::string("GET"));
        EXPECT_TRUE(!hello.reset_error_.has_value());

        // Larger than both the client's and the server's per-stream output
        // budget (256 KiB) and the initial stream window (1 MiB): the upload
        // and the echo only complete if DATA credit is returned as consumed.
        std::string upload(1536 * 1024, '\0');
        for (std::size_t index = 0; index < upload.size(); ++index) {
            upload[index] = static_cast<char>('a' + index % 23);
        }
        const auto echo = client.request("POST", "/echo", {{"content-type", "application/octet-stream"}}, upload);
        EXPECT_TRUE(echo.status_ == 200);
        EXPECT_TRUE(echo.header("content-length") == std::string(std::to_string(upload.size())));
        EXPECT_TRUE(echo.body_ == upload);

        // Incremental reading: chunks taken one at a time reassemble the body.
        const std::string streamed_upload(96 * 1024, 's');
        const auto stream_id = client.start_request("POST", "/echo", {{"content-type", "application/octet-stream"}}, streamed_upload);
        EXPECT_TRUE(client.wait_for_response_head(stream_id).status_ == 200);
        std::string streamed{};
        while (auto chunk = client.read_body_chunk(stream_id, 5s)) {
            EXPECT_TRUE(!chunk->empty());
            streamed += *chunk;
        }
        EXPECT_TRUE(streamed == streamed_upload);
        const auto streamed_response = client.finish_response(stream_id);
        EXPECT_TRUE(streamed_response.status_ == 200);
        EXPECT_TRUE(streamed_response.body_.empty());

        const auto missing = client.request("GET", "/missing");
        EXPECT_TRUE(missing.status_ == 404);

        const auto shutdown = client.request("GET", "/shutdown");
        EXPECT_TRUE(shutdown.status_ == 200);
        EXPECT_TRUE(shutdown.body_ == "draining");
        EXPECT_TRUE(client.wait_until([&] {
            return client.closed();
        }, 5s));
        // Streams 0, 4, 8, 12 and 16 were processed; 20 is the first that was not.
        EXPECT_TRUE(client.goaway_ids() == (std::vector<std::optional<ruvia::http_stream_id>>{std::nullopt, 20}));
        EXPECT_EQ(client.application_error(), std::optional(ruvia::http3_error_code::no_error));
        EXPECT_FALSE(client.transport_error().has_value());
    }
    EXPECT_TRUE(server.join().empty());
}

TEST(Ruvia, http3_client_does_not_replay_an_admitted_post_when_drain_ends) {
    asio::io_context io;
    ruvia::test::udp_port_reservation reservation(io);
    ruvia::test::tls_identity identity("localhost");
    ruvia::configure_http3_server_tls_context(*identity.context_.native_handle(), ruvia::http3_quic_early_data::disabled);
    udp_h3_test_server server(identity.context_.native_handle(), reservation.endpoint());
    ruvia::event_loop_attachment attachment(io);
    const std::string origin = "https://localhost:" + std::to_string(reservation.endpoint().port());
    ruvia::http_client_config config{.base_url_ = origin, .versions_ = {.http1_ = false, .http2_ = false, .http3_ = true}};
    config.tls_.ca_file_ = identity.ca_file_;
    config.request_timeout_ = 5s;

    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(attachment.loop(), config);
        const auto result = co_await client.executor().post("/drain-interrupted").body("work").send();
        EXPECT_FALSE(result.has_value());
        if (!result) {
            EXPECT_TRUE(result.error().request_written());
            EXPECT_EQ(result.error().code(), ruvia::make_error_code(ruvia::http_client_errc::io_error));
        }
        co_await client.shutdown();
    };
    ruvia::test::run_worker_tasks(attachment, run());
    EXPECT_TRUE(server.join().empty());
}

TEST(Ruvia, http3_client_reports_the_response_abort_class_to_the_peer) {
    asio::io_context io;
    ruvia::test::udp_port_reservation reservation(io);
    ruvia::test::tls_identity identity("localhost");
    ruvia::configure_http3_server_tls_context(*identity.context_.native_handle(), ruvia::http3_quic_early_data::disabled);
    udp_h3_test_server server(identity.context_.native_handle(), reservation.endpoint());
    ruvia::blocking_pool preparation({.thread_count_ = 1});
    ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = &preparation});
    const std::string origin = "https://localhost:" + std::to_string(reservation.endpoint().port());
    ruvia::http_client_config config{.base_url_ = origin, .connection_limits_ = {.max_open_ = 1}, .max_decompressed_response_bytes_ = 64, .versions_ = {.http1_ = false, .http2_ = false, .http3_ = true}};
    config.tls_.ca_file_ = identity.ca_file_;
    config.request_timeout_ = 5s;

    const auto run = [&]() -> ruvia::task<void> {
        auto loop = attachment.loop();
        ruvia::http_client client(loop, config);
        std::exception_ptr failure;
        try {
            auto response = (co_await client.executor().get("/response-budget").send()).value();
            const auto body = co_await response.body().read_text();
            EXPECT_FALSE(body.has_value());
            if (!body) {
                EXPECT_EQ(body.error().code(), ruvia::make_error_code(ruvia::http_client_errc::response_too_large));
            }
            const auto stop = co_await ruvia::run_blocking(loop.worker(), [&server] {
                return server.wait_for_response_stop();
            });
            EXPECT_EQ(stop.value(), std::optional(ruvia::http3_error_code::message_error));
            auto recovery = (co_await client.executor().get("/hello").send()).value();
            const auto recovered = (co_await recovery.bytes()).value();
            EXPECT_EQ(recovered.text(), "hello over http/3");
            EXPECT_EQ(recovery.connection_info().id_, response.connection_info().id_);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
    preparation.join();
    EXPECT_TRUE(server.join().empty());
}

TEST(Ruvia, http3_test_client_rejects_a_certificate_for_another_server_name) {
    asio::io_context io;
    ruvia::test::udp_port_reservation reservation(io);
    ruvia::test::tls_identity identity("localhost");
    ruvia::configure_http3_server_tls_context(*identity.context_.native_handle(), ruvia::http3_quic_early_data::disabled);
    udp_h3_test_server server(identity.context_.native_handle(), reservation.endpoint());

    EXPECT_TRUE(ruvia::test::throws_on([&] {
        ruvia::test::http3_test_client client(reservation.endpoint(), identity.ca_file_, "other.example", 5s);
    }));
    // The client's CONNECTION_CLOSE ends the server's only connection.
    EXPECT_TRUE(server.join().empty());
}

namespace http3_resumption_test {

using namespace std::chrono_literals;

std::atomic<std::size_t> unsafe_requests{0};
std::atomic<std::size_t> early_retries{0};

class routes final {
public:
    RUVIA_ROUTES_BEGIN(routes)
    RUVIA_GET("/resumption/safe", safe);
    RUVIA_POST("/resumption/unsafe", unsafe);
    RUVIA_GET("/resumption/worker", worker);
    RUVIA_GET("/resumption/retry", retry);
    RUVIA_GET("/resumption/body", body);
    RUVIA_GET("/resumption/advertise", advertise);
    RUVIA_GET("/resumption/reprioritize", reprioritize);
    RUVIA_GET("/resumption/route", route);
    RUVIA_POST("/resumption/route", route_upload);
    RUVIA_ROUTES_END

    // What the origin saw of an outbound request route: TLS server name,
    // :authority, the QUIC connection and whether the request was early data.
    ruvia::task<ruvia::http_response> route(ruvia::context& context) {
        const auto* tls = context.connection().tls();
        std::string result(tls != nullptr ? tls->server_name() : std::string_view());
        result.append("|").append(context.request().authority()).append("|");
        result.append(std::to_string(context.connection().connection_id())).append("|");
        result.append(context.early_data() ? "early" : "one-rtt");
        auto response = context.text(std::move(result));
        if (const auto alt_used = context.request().header("alt-used")) {
            response.header("x-received-alt-used", *alt_used);
        }
        if (const auto advertised = context.request().header("x-advertise-alternative")) {
            response.header("alt-svc", *advertised);
        }
        co_return response;
    }

    ruvia::task<ruvia::http_response> route_upload(ruvia::context& context) {
        (void)co_await context.read_body_text_view();
        co_return co_await route(context);
    }

    ruvia::task<ruvia::http_response> safe(ruvia::context& context) {
        co_return context.text(context.early_data() ? "early" : "one-rtt");
    }

    ruvia::task<ruvia::http_response> unsafe(ruvia::context& context) {
        ++unsafe_requests;
        co_return context.text(context.early_data() ? "unsafe-early" : "unsafe-one-rtt");
    }

    ruvia::task<ruvia::http_response> retry(ruvia::context& context) {
        if (context.early_data()) {
            ++early_retries;
            if (context.request().query("slow").has_value()) {
                (void)co_await ruvia::sleep_for(context.worker(), 300ms, context.stop_token());
            }
            co_return context.text("retry after handshake", {.status_ = ruvia::http_status::too_early});
        }
        co_return context.text("retried");
    }

    ruvia::task<ruvia::http_response> body(ruvia::context& context) {
        const auto bytes = co_await context.read_body_text_view();
        std::string result(context.early_data() ? "early:" : "one-rtt:");
        result.append(bytes);
        co_return context.text(std::move(result));
    }

    ruvia::task<ruvia::http_response> worker(ruvia::context& context) {
        const auto id = std::string(std::to_string(context.worker().id()));
        co_return context.text(std::string(id.data(), id.size()));
    }

    ruvia::task<ruvia::http_response> advertise(ruvia::context& context) {
        constexpr std::array<std::string_view, 2> origins{
            "https://localhost:8443",
            "https://api.localhost:8443",
        };
        EXPECT_TRUE(context.advertise_origins(origins));
        const auto pri = context.request().priority();
        std::string text("u=" + std::string(std::to_string(pri.urgency_.value())) + ",i=" + (pri.incremental_ ? "1" : "0"));
        co_return context.text(std::string(text.data(), text.size()), {.priority_ = ruvia::http_priority_fields{.urgency_ = ruvia::http_priority_urgency(2), .incremental_ = true}});
    }

    ruvia::task<void> reprioritize(ruvia::context& context) {
        auto& stream = context.stream_text();
        if (co_await stream.commit() == ruvia::stream_commit_result::completed) {
            co_return;
        }
        const auto initial = context.request().priority();
        std::string first("u=" + std::string(std::to_string(initial.urgency_.value())) + ",i=" + (initial.incremental_ ? "1" : "0") + "\n");
        co_await stream.write(first);
        for (int poll = 0; poll < 50; ++poll) {
            const auto current = context.request().priority();
            if (current.urgency_.value() == 1 && current.incremental_) {
                break;
            }
            (void)co_await ruvia::sleep_for(context.worker(), 10ms, context.stop_token());
        }
        const auto updated = context.request().priority();
        std::string second("u=" + std::string(std::to_string(updated.urgency_.value())) + ",i=" + (updated.incremental_ ? "1" : "0"));
        co_await stream.write(second);
        co_await stream.finish();
    }
};

// One application and two independently keyed listeners. This also makes a
// ticket from the opt-in listener a real rejected-0RTT input on the default one.
class server final {
public:
    server() :
        enabled_tcp_(io_),
        disabled_tcp_(io_),
        retry_tcp_(io_),
        enabled_udp_(io_),
        disabled_udp_(io_),
        retry_udp_(io_),
        base_url_("https://localhost:" + std::string(std::to_string(enabled_udp_.endpoint().port()))),
        retry_base_url_("https://localhost:" + std::string(std::to_string(retry_udp_.endpoint().port()))),
        identity_("localhost", "DNS:localhost,DNS:a.localhost,DNS:b.localhost,DNS:c.localhost"),
        app_(ruvia::app()) {
        const auto& key = identity_.private_key_file();
        app_.set_workers({.worker_count_ = 4})
            .set_listeners(
                {{
                     .address_ = "127.0.0.1",
                     .https_ = enabled_tcp_.endpoint().port(),
                     .http3_ = enabled_udp_.endpoint().port(),
                     .http3_early_data_ = true,
                     .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity_.ca_file_, .private_key_file_ = key}}},
                 },
                    {
                        .address_ = "127.0.0.1",
                        .https_ = disabled_tcp_.endpoint().port(),
                        .http3_ = disabled_udp_.endpoint().port(),
                        .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity_.ca_file_, .private_key_file_ = key}}},
                    },
                    {
                        .address_ = "127.0.0.1",
                        .https_ = retry_tcp_.endpoint().port(),
                        .http3_ = retry_udp_.endpoint().port(),
                        .http3_retry_ = true,
                        .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity_.ca_file_, .private_key_file_ = key}}},
                    }})
            .add_start_hook([this] {
            started_.set_value();
        });
        auto ready = started_.get_future();
        run_.emplace(app_);
        ruvia::test::wait_until([&] {
            if (const auto failure = run_->failure()) {
                std::rethrow_exception(failure);
            }
            return ready.wait_for(0s) == std::future_status::ready;
        }, 10s);
        ready.get();
    }

    ~server() = default;

    server(const server&) = delete;
    server& operator=(const server&) = delete;

    [[nodiscard]] ruvia::test::http3_test_client connect(bool enabled = true, const ruvia::test::http3_test_resumption* ticket = nullptr, bool early = false) {
        if (const auto failure = run_->failure()) {
            std::rethrow_exception(failure);
        }
        return ruvia::test::http3_test_client(enabled ? enabled_udp_.endpoint() : disabled_udp_.endpoint(), identity_.ca_file_, "localhost", 5s, ticket, early);
    }

    [[nodiscard]] ruvia::test::http3_test_client connect_retry() {
        if (const auto failure = run_->failure()) {
            std::rethrow_exception(failure);
        }
        return ruvia::test::http3_test_client(retry_udp_.endpoint(), identity_.ca_file_, "localhost", 5s);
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

    [[nodiscard]] ruvia::http_client_config retry_outbound_config() const {
        auto config = outbound_config();
        config.base_url_ = retry_base_url_;
        config.http3_.enable_early_data_ = false;
        return config;
    }

    [[nodiscard]] ruvia::http_client_config outbound_config() const {
        ruvia::http_client_config config{.base_url_ = base_url_};
        config.versions_ = ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true};
        config.http3_.enable_early_data_ = true;
        config.idle_timeout_ = 100ms;
        config.tls_.ca_file_ = identity_.ca_file_;
        return config;
    }

    [[nodiscard]] static server& shared() {
        static server instance;
        return instance;
    }

private:
    asio::io_context io_;
    ruvia::test::tcp_port_reservation enabled_tcp_;
    ruvia::test::tcp_port_reservation disabled_tcp_;
    ruvia::test::tcp_port_reservation retry_tcp_;
    ruvia::test::udp_port_reservation enabled_udp_;
    ruvia::test::udp_port_reservation disabled_udp_;
    ruvia::test::udp_port_reservation retry_udp_;
    std::string base_url_{};
    std::string retry_base_url_{};
    ruvia::test::tls_identity identity_;
    ruvia::application& app_;
    std::promise<void> started_;
    std::optional<ruvia::test::app_run> run_;
};

ruvia::test::http3_test_resumption ticket(bool enabled = true) {
    auto client = server::shared().connect(enabled);
    const auto response = client.request("GET", "/resumption/safe");
    if (response.status_ != 200 || response.body_ != "one-rtt") {
        throw std::runtime_error("HTTP/3 resumption setup did not complete a regular request");
    }
    return client.capture_resumption();
}

ruvia::task<void> exercise_outbound_resumption(ruvia::event_loop_ref loop, ruvia::http_client_config config) {
    ruvia::http_client owner(loop, config);
    std::exception_ptr failure;
    try {
        auto client = owner.executor();
        {
            auto response = (co_await client.get("/resumption/safe").send()).value();
            auto text = (co_await response.bytes()).value();
            EXPECT_TRUE(response.ok());
            EXPECT_EQ(text.text(), "one-rtt");
        }
        // Let the pool expire the transport while retaining its TLS ticket.
        (void)co_await ruvia::sleep_for(owner.worker(), 250ms);
        {
            auto response = (co_await client.get("/resumption/safe").send()).value();
            auto text = (co_await response.bytes()).value();
            EXPECT_TRUE(response.ok());
            // TLS resumption can succeed while pacing delays HEADERS until 1-RTT.
            // The ordered early-flight tests below verify actual 0-RTT delivery.
            EXPECT_TRUE(text.text() == "early" || text.text() == "one-rtt");
        }
        (void)co_await ruvia::sleep_for(owner.worker(), 250ms);
        {
            const auto before = early_retries.load();
            // The first stream is already admitted when the origin delays its
            // 425 beyond this acquisition bound. Replay needs its own budget.
            auto response = (co_await client.get("/resumption/retry").query("slow", "1").configure({.timeouts_ = {.acquire_ = 150ms}}).send()).value();
            auto text = (co_await response.bytes()).value();
            EXPECT_TRUE(response.ok());
            EXPECT_EQ(text.text(), "retried");
            EXPECT_EQ(early_retries.load() - before, 1U);
        }
        (void)co_await ruvia::sleep_for(owner.worker(), 250ms);
        {
            auto response = (co_await client.get("/resumption/body").body("buffered").send()).value();
            auto text = (co_await response.bytes()).value();
            EXPECT_TRUE(response.ok());
            EXPECT_EQ(text.text(), "one-rtt:buffered");
        }
    } catch (...) {
        failure = std::current_exception();
    }
    co_await owner.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

// A real UDP relay gates encrypted packets after the public client has received
// an authenticated response. A migration cannot receive a path-validation reply
// while blocked, independent of scheduler and network timing.
class migration_relay final {
public:
    migration_relay(const ruvia::event_loop_ref& loop, asio::ip::udp::endpoint server) :
        socket_(ruvia::asio_context(loop), {asio::ip::address_v4::loopback(), 0}),
        server_(server),
        done_(loop.worker()) {
        asio::co_spawn(ruvia::asio_executor(loop), serve(), [this](std::exception_ptr failure) {
            failure_ = failure;
            complete_ = true;
            done_.notify();
        });
    }
    [[nodiscard]] std::uint16_t port() const {
        return socket_.local_endpoint().port();
    }
    void block() noexcept {
        blocked_ = true;
    }
    [[nodiscard]] ruvia::task<void> shutdown() {
        std::error_code ignored;
        socket_.close(ignored);
        while (!complete_) {
            co_await done_.wait();
        }
        if (failure_) {
            std::rethrow_exception(failure_);
        }
    }

private:
    asio::awaitable<void> serve() {
        std::array<std::byte, 65536> bytes;
        for (;;) {
            asio::ip::udp::endpoint sender;
            std::error_code error;
            const auto size = co_await socket_.async_receive_from(asio::buffer(bytes), sender, asio::redirect_error(asio::use_awaitable, error));
            if (error == asio::error::operation_aborted || error == asio::error::bad_descriptor) {
                co_return;
            }
            if (error) {
                throw std::system_error(error);
            }
            if (blocked_) {
                continue;
            }
            if (sender != server_) {
                client_ = sender;
            }
            co_await socket_.async_send_to(asio::buffer(bytes.data(), size), sender == server_ ? client_ : server_, asio::redirect_error(asio::use_awaitable, error));
            if (error == asio::error::operation_aborted || error == asio::error::bad_descriptor) {
                co_return;
            }
            if (error) {
                throw std::system_error(error);
            }
        }
    }
    asio::ip::udp::socket socket_;
    asio::ip::udp::endpoint server_;
    asio::ip::udp::endpoint client_;
    ruvia::worker_signal done_;
    std::exception_ptr failure_;
    bool blocked_{};
    bool complete_{};
};

ruvia::task<void> exercise_blocked_migration(ruvia::event_loop_attachment& attachment, ruvia::http_client_config config, asio::ip::udp::endpoint remote, int mode) {
    const auto loop = attachment.loop();
    migration_relay relay(loop, remote);
    const std::string base_url("https://localhost:" + std::string(std::to_string(relay.port())));
    config.base_url_ = base_url;
    config.idle_timeout_ = 30s;
    config.connect_timeout_ = mode == 2 ? 100ms : 2s;
    config.http3_.enable_early_data_ = false;
    ruvia::http_client owner(loop, config);
    std::exception_ptr failure;
    try {
        auto client = owner.executor();
        {
            ruvia::http_client_request_options warm_options;
            warm_options.dial_host_.emplace("127.0.0.1");
            auto warm = (co_await client.get("/resumption/safe").configure(std::move(warm_options)).send()).value();
            EXPECT_TRUE(warm.ok());
            (void)co_await warm.bytes();
        }
        relay.block();
        ruvia::stop_source stop;
        ruvia::operation_options options{.timeout_ = mode == 1 ? 20ms : 5s, .stop_token_ = stop.token()};
        std::optional<std::error_code> outcome;
        bool complete = false;
        const auto migrate = [&]() -> ruvia::task<void> {
            const auto migrated = co_await client.with_options(options).migrate(ruvia::ip_address("127.0.0.1"));
            if (!migrated.has_value()) {
                outcome = migrated.error().code();
            }
            complete = true;
        };
        ruvia::task_group tasks(loop.worker());
        const auto started = std::chrono::steady_clock::now();
        tasks.spawn(migrate());
        (void)co_await ruvia::sleep_for(loop.worker(), 5ms);
        if (mode == 0 || mode == 3 || mode == 4) {
            EXPECT_FALSE(complete);
        }
        if (mode == 0) {
            stop.request_stop();
        } else if (mode == 3) {
            owner.request_stop();
        } else if (mode == 4) {
            attachment.request_stop();
        }
        co_await tasks.join();
        if (mode == 1 || mode == 2) {
            EXPECT_LT(std::chrono::steady_clock::now() - started, 1s);
        }
        EXPECT_TRUE(complete);
        EXPECT_TRUE(outcome.has_value());
        if (outcome) {
            EXPECT_EQ(*outcome, mode == 0 ? std::make_error_code(std::errc::operation_canceled) : (mode == 3 || mode == 4 ? ruvia::make_error_code(ruvia::http_client_errc::closing) : std::make_error_code(std::errc::timed_out)));
        }
    } catch (...) {
        failure = std::current_exception();
    }
    co_await owner.shutdown();
    co_await relay.shutdown();
    attachment.request_stop();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

ruvia::task<void> exercise_outbound_migration(ruvia::event_loop_ref loop, ruvia::http_client_config config) {
    config.idle_timeout_ = 30s;
    config.http3_.enable_early_data_ = false;
    ruvia::http_client owner(loop, config);
    std::exception_ptr failure;
    try {
        auto client = owner.executor();
        std::string worker{};
        for (int change = 0; change <= 16; ++change) {
            if (change != 0) {
                EXPECT_TRUE((co_await client.migrate(ruvia::ip_address("127.0.0.1"))).has_value());
            }
            auto response = (co_await client.get("/resumption/worker").send()).value();
            auto text = (co_await response.bytes()).value();
            EXPECT_TRUE(response.ok());
            if (change == 0) {
                worker = text.text();
            } else {
                EXPECT_EQ(text.text(), worker);
            }
            if (change == 0) {
                ruvia::stop_source stop;
                stop.request_stop();
                const auto migrated = co_await client.with_options({.timeout_ = 1ms, .stop_token_ = stop.token()}).migrate(ruvia::ip_address("127.0.0.1"));
                EXPECT_FALSE(migrated.has_value());
                if (!migrated.has_value()) {
                    EXPECT_EQ(migrated.error().code(), std::make_error_code(std::errc::operation_canceled));
                }
            }
        }
    } catch (...) {
        failure = std::current_exception();
    }
    co_await owner.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

ruvia::task<void> exercise_outbound_features(ruvia::event_loop_ref loop, ruvia::http_client_config config, ruvia::http_client_config retry_config) {
    config.idle_timeout_ = 30s;
    config.http3_.enable_early_data_ = false;
    config.advertisements_.receive_origins_ = true;
    ruvia::http_client owner(loop, config);
    ruvia::http_client retry_owner(loop, retry_config);
    std::optional<ruvia::http_client_advertisement> advertisement;
    std::exception_ptr failure;
    try {
        auto client = owner.executor();
        {
            auto response = (co_await client.get("/resumption/advertise").set_header("priority", "u=4, i").send()).value();
            auto text = (co_await response.bytes()).value();
            EXPECT_TRUE(response.ok());
            EXPECT_EQ(text.text(), "u=4,i=1");
            EXPECT_EQ(response.header("priority"), std::optional<std::string_view>("u=2, i"));
            advertisement = client.next_advertisement();
        }
        {
            auto response = (co_await client.get("/resumption/reprioritize").set_header("priority", "u=6").send()).value();
            EXPECT_TRUE(response.ok());
            auto first = co_await response.body().read_text();
            EXPECT_TRUE(first.has_value() && first->has_value() && **first == "u=6,i=0\n");
            EXPECT_TRUE(response.reprioritize({.urgency_ = ruvia::http_priority_urgency(1), .incremental_ = true}).has_value());
            std::string remainder{};
            while (true) {
                auto chunk = co_await response.body().read_text();
                EXPECT_TRUE(chunk.has_value());
                if (!chunk.has_value() || !chunk->has_value()) {
                    break;
                }
                remainder.append(**chunk);
            }
            EXPECT_EQ(remainder, "u=1,i=1");
        }
        {
            auto retry_client = retry_owner.executor();
            auto response = (co_await retry_client.get("/resumption/safe").send()).value();
            auto text = (co_await response.bytes()).value();
            EXPECT_TRUE(response.ok());
            EXPECT_EQ(text.text(), "one-rtt");
        }
    } catch (...) {
        failure = std::current_exception();
    }
    co_await retry_owner.shutdown();
    co_await owner.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
    EXPECT_TRUE(advertisement.has_value());
    if (advertisement) {
        EXPECT_EQ(advertisement->protocol_version(), ruvia::http_protocol_version::http3);
        const auto* origins = advertisement->origins();
        EXPECT_NE(origins, nullptr);
        if (origins != nullptr) {
            EXPECT_EQ(origins->origins_, (std::vector<std::string>{"https://localhost:8443", "https://api.localhost:8443"}));
        }
    }
}

ruvia::task<void> run_resumption_lane(ruvia::http_executor c, ruvia::http_executor rc, int lane) {
    for (int round = 0; round < 4; ++round) {
        auto r1 = (co_await c.get("/resumption/retry").send()).value();
        EXPECT_TRUE(r1.ok());
        auto t1 = (co_await r1.bytes()).value();
        EXPECT_EQ(t1.text(), "retried");

        const std::string payload("payload-" + std::string(std::to_string(lane)) + "-" + std::string(std::to_string(round)));
        auto r2 = (co_await c.get("/resumption/body").body(payload).send()).value();
        EXPECT_TRUE(r2.ok());
        auto t2 = (co_await r2.bytes()).value();
        EXPECT_TRUE(t2.text() == std::string("early:") + payload || t2.text() == std::string("one-rtt:") + payload);

        auto r3 = (co_await rc.get("/resumption/safe").send()).value();
        EXPECT_TRUE(r3.ok());
        auto t3 = (co_await r3.bytes()).value();
        EXPECT_EQ(t3.text(), "one-rtt");
    }
}

ruvia::task<void> exercise_concurrent_early_data_and_retry_worker(ruvia::event_loop_ref loop, ruvia::http_client_config config, ruvia::http_client_config retry_config) {
    config.connection_limits_.max_open_ = 2;
    config.http3_.enable_early_data_ = true;
    config.advertisements_.receive_origins_ = true;
    retry_config.connection_limits_.max_open_ = 2;
    ruvia::http_client owner(loop, config);
    ruvia::http_client retry_owner(loop, retry_config);
    std::exception_ptr err;
    try {
        {
            auto seed = (co_await owner.executor().get("/resumption/safe").send()).value();
            EXPECT_TRUE(seed.ok());
            (void)co_await seed.bytes();
        }
        ruvia::task_group scope(loop.worker());
        for (int lane = 0; lane < 8; ++lane) {
            scope.spawn(run_resumption_lane(owner.executor(), retry_owner.executor(), lane));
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
}

struct route_observation final {
    std::string server_name_;
    std::string authority_;
    std::string origin_connection_;
    bool early_{false};
    std::uint64_t client_connection_{};
    bool reused_{false};
};

ruvia::task<route_observation> observe_route(ruvia::http_executor client, ruvia::http_client_request_options options) {
    auto response = (co_await client.get("/resumption/route").configure(std::move(options)).send()).value();
    EXPECT_TRUE(response.ok());
    EXPECT_TRUE(response.protocol_version() == ruvia::http_protocol_version::http3);
    const auto body = (co_await response.bytes()).value();
    const auto text = body.text();
    const auto first = text.find('|');
    const auto second = text.find('|', first + 1);
    const auto third = text.find('|', second + 1);
    route_observation observed;
    observed.server_name_ = text.substr(0, first);
    observed.authority_ = text.substr(first + 1, second - first - 1);
    observed.origin_connection_ = text.substr(second + 1, third - second - 1);
    observed.early_ = text.substr(third + 1) == "early";
    observed.client_connection_ = response.connection_info().id_;
    observed.reused_ = response.connection_info().reused_;
    co_return observed;
}

[[nodiscard]] ruvia::http_client_request_options route_options(std::string_view authority, std::optional<std::string_view> server_name = std::nullopt, std::optional<std::string_view> dial_host = std::nullopt) {
    ruvia::http_client_request_options options;
    options.authority_.emplace(authority);
    if (server_name) {
        options.server_name_.emplace(*server_name);
    }
    if (dial_host) {
        options.dial_host_.emplace(*dial_host);
    }
    return options;
}

ruvia::task<void> exercise_outbound_routes(ruvia::event_loop_ref loop, ruvia::http_client_config config, std::uint16_t port) {
    config.http3_.enable_early_data_ = false;
    config.idle_timeout_ = 10s;
    ruvia::http_client owner(loop, config);
    std::exception_ptr failure;
    try {
        const auto client = owner.executor();
        const auto authority = [port](std::string_view host) {
            return std::string(host).append(":").append(std::to_string(port));
        };
        const auto a = co_await observe_route(client, route_options(authority("a.localhost")));
        EXPECT_EQ(a.server_name_, "a.localhost");
        EXPECT_EQ(a.authority_, authority("a.localhost"));
        EXPECT_FALSE(a.reused_);
        const auto again = co_await observe_route(client, route_options(authority("a.localhost")));
        EXPECT_TRUE(again.reused_);
        EXPECT_EQ(again.client_connection_, a.client_connection_);
        EXPECT_EQ(again.origin_connection_, a.origin_connection_);
        // :authority is not part of the connection key: the same server name
        // carries another authority on the same QUIC connection.
        const auto shared = co_await observe_route(client, route_options(authority("c.localhost"), "a.localhost"));
        EXPECT_EQ(shared.server_name_, "a.localhost");
        EXPECT_EQ(shared.authority_, authority("c.localhost"));
        EXPECT_EQ(shared.client_connection_, a.client_connection_);
        EXPECT_EQ(shared.origin_connection_, a.origin_connection_);
        const auto b = co_await observe_route(client, route_options(authority("b.localhost")));
        EXPECT_EQ(b.server_name_, "b.localhost");
        EXPECT_EQ(b.authority_, authority("b.localhost"));
        EXPECT_FALSE(b.reused_);
        EXPECT_NE(b.client_connection_, a.client_connection_);
        EXPECT_NE(b.origin_connection_, a.origin_connection_);
        EXPECT_EQ(client.stats().open_connections_, 2U);
    } catch (...) {
        failure = std::current_exception();
    }
    co_await owner.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

// Each idle period retires the QUIC connection and lets the pool reclaim its
// owner; resumption state survives only in the pool's per-route ticket cache.
ruvia::task<route_observation> observe_after_idle(ruvia::event_loop_ref& loop, ruvia::http_executor client, ruvia::http_client_request_options options) {
    (void)co_await ruvia::sleep_for(loop.worker(), 250ms);
    co_return co_await observe_route(client, std::move(options));
}

ruvia::task<void> exercise_route_tickets(ruvia::event_loop_ref loop, ruvia::http_client_config config, std::uint16_t port) {
    config.http3_.enable_early_data_ = true;
    ruvia::http_client owner(loop, config);
    std::exception_ptr failure;
    try {
        const auto client = owner.executor();
        const auto authority = std::string("a.localhost:").append(std::to_string(port));
        const auto first = co_await observe_route(client, route_options(authority));
        EXPECT_FALSE(first.early_);
        // The route's own ticket resumes it with 0-RTT on a new connection.
        bool resumed = false;
        for (int attempt = 0; attempt != 8 && !resumed; ++attempt) {
            resumed = (co_await observe_after_idle(loop, client, route_options(authority))).early_;
        }
        EXPECT_TRUE(resumed);
        // The same server name and endpoint reached through another dial host
        // is another route: route A's ticket is never offered, so its first
        // request cannot be early data even though the origin would accept it.
        const auto other_dial = co_await observe_after_idle(loop, client, route_options(authority, std::nullopt, "127.0.0.1"));
        EXPECT_EQ(other_dial.server_name_, "a.localhost");
        EXPECT_FALSE(other_dial.early_);
        // Another server name on the same dial target starts without a ticket too.
        const auto other_name = co_await observe_after_idle(loop, client, route_options(std::string("b.localhost:").append(std::to_string(port))));
        EXPECT_EQ(other_name.server_name_, "b.localhost");
        EXPECT_FALSE(other_name.early_);
        // Route A still resumes from its own ticket afterwards.
        resumed = false;
        for (int attempt = 0; attempt != 8 && !resumed; ++attempt) {
            resumed = (co_await observe_after_idle(loop, client, route_options(authority))).early_;
        }
        EXPECT_TRUE(resumed);
    } catch (...) {
        failure = std::current_exception();
    }
    co_await owner.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

// Alt-Svc is learned and used per route (dial host, dial port, server name).
ruvia::task<void> exercise_route_alt_svc(ruvia::event_loop_ref loop, ruvia::http_client_config config, std::uint16_t tcp_port, std::uint16_t udp_port) {
    const std::string base_url("https://localhost:" + std::string(std::to_string(tcp_port)));
    config.base_url_ = base_url;
    config.dial_host_ = "127.0.0.1";
    config.versions_ = ruvia::http_client_versions{.http3_ = true};
    config.http3_.enable_early_data_ = false;
    config.idle_timeout_ = 10s;
    ruvia::http_client owner(loop, config);
    std::exception_ptr failure;
    try {
        const auto client = owner.executor();
        const auto authority = [tcp_port](std::string_view host) {
            return std::string(host).append(":").append(std::to_string(tcp_port));
        };
        const auto fetch = [&](std::string_view host, bool use_alternative, std::optional<std::string_view> caller_alt_used = std::nullopt) -> ruvia::task<std::pair<ruvia::http_protocol_version, std::string>> {
            auto request = client.get("/resumption/route").configure(route_options(authority(host)));
            if (caller_alt_used) {
                request.set_header("Alt-Used", *caller_alt_used);
            }
            auto response = (co_await std::move(request).send()).value();
            EXPECT_TRUE(response.ok());
            const auto alt_used = response.header("x-received-alt-used");
            if (caller_alt_used) {
                EXPECT_EQ(alt_used, caller_alt_used);
            } else if (use_alternative) {
                EXPECT_EQ(alt_used, std::string(host) + ":" + std::to_string(udp_port));
            } else {
                EXPECT_FALSE(alt_used);
            }
            const auto body = (co_await response.bytes()).value();
            co_return std::pair{response.protocol_version(), std::string(body.text())};
        };
        const auto learned = co_await fetch("a.localhost", false);
        EXPECT_TRUE(learned.first != ruvia::http_protocol_version::http3);
        const auto upgraded = co_await fetch("a.localhost", true);
        EXPECT_TRUE(upgraded.first == ruvia::http_protocol_version::http3);
        EXPECT_TRUE(upgraded.second.starts_with("a.localhost|" + authority("a.localhost") + "|"));
        const auto caller_supplied = co_await fetch("a.localhost", true, "caller.example:8443");
        EXPECT_EQ(caller_supplied.first, ruvia::http_protocol_version::http3);
        // Another route has not learned the alternative yet.
        const auto other = co_await fetch("b.localhost", false);
        EXPECT_TRUE(other.first != ruvia::http_protocol_version::http3);
        const auto other_upgraded = co_await fetch("b.localhost", true);
        EXPECT_TRUE(other_upgraded.first == ruvia::http_protocol_version::http3);
        // An HTTP/3-only request connects directly, even when it reuses the
        // same QUIC endpoint as an earlier request that used Alt-Svc.
        auto direct_options = route_options("a.localhost:443");
        direct_options.versions_ = ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true};
        direct_options.dial_port_ = ruvia::port_number(udp_port);
        auto direct = (co_await client.get("/resumption/route").configure(std::move(direct_options)).send()).value();
        EXPECT_EQ(direct.protocol_version(), ruvia::http_protocol_version::http3);
        EXPECT_FALSE(direct.header("x-received-alt-used"));
        const auto direct_body = (co_await direct.bytes()).value();
        EXPECT_TRUE(direct_body.text().starts_with("a.localhost|a.localhost|"));
        EXPECT_TRUE(other_upgraded.second.starts_with("b.localhost|"));

        // Protocol alone can distinguish the advertised service. The TCP
        // override lets the test advertise HTTP/3 at the same logical authority.
        const auto same_authority = "c.localhost:" + std::to_string(udp_port);
        const auto same_endpoint = [&] {
            auto options = route_options(same_authority);
            options.dial_port_ = ruvia::port_number(tcp_port);
            return options;
        };
        auto announced = (co_await client.get("/resumption/route").configure(same_endpoint()).send()).value();
        EXPECT_NE(announced.protocol_version(), ruvia::http_protocol_version::http3);
        EXPECT_FALSE(announced.header("x-received-alt-used"));
        (void)co_await announced.bytes();
        auto same = (co_await client.get("/resumption/route").configure(same_endpoint()).send()).value();
        EXPECT_EQ(same.protocol_version(), ruvia::http_protocol_version::http3);
        EXPECT_EQ(same.header("x-received-alt-used"), same_authority);
        (void)co_await same.bytes();

        // Refreshing either route must preserve the other's advertisement.
        for (const std::string_view host : {"a.localhost", "b.localhost"}) {
            auto options = route_options(authority(host));
            options.versions_ = ruvia::http_client_versions{.http2_ = false, .http3_ = false};
            auto refreshed = (co_await client.get("/resumption/route").configure(std::move(options)).send()).value();
            EXPECT_NE(refreshed.protocol_version(), ruvia::http_protocol_version::http3);
            (void)co_await refreshed.bytes();
            for (const std::string_view retained_host : {"a.localhost", "b.localhost"}) {
                const auto retained = co_await fetch(retained_host, true);
                EXPECT_EQ(retained.first, ruvia::http_protocol_version::http3);
                EXPECT_TRUE(retained.second.starts_with(retained_host));
            }
        }

        // An explicit advertised host identifies the alternative for uploads
        // as well as for requests without a body.
        const auto explicit_endpoint = "localhost:" + std::to_string(udp_port);
        auto tcp_options = route_options(authority("a.localhost"));
        tcp_options.versions_ = ruvia::http_client_versions{.http2_ = false, .http3_ = false};
        auto advertisement = (co_await client.get("/resumption/route").configure(std::move(tcp_options)).set_header("x-advertise-alternative", "h3=\"" + explicit_endpoint + '"').send()).value();
        EXPECT_EQ(advertisement.protocol_version(), ruvia::http_protocol_version::http11);
        (void)co_await advertisement.bytes();
        auto upload = (co_await client.post("/resumption/route").configure(route_options(authority("a.localhost"))).upload()).value();
        EXPECT_TRUE((co_await upload.body().write(std::string_view("streamed"))).has_value());
        EXPECT_TRUE((co_await upload.body().finish()).has_value());
        auto uploaded = (co_await upload.response()).value();
        EXPECT_EQ(uploaded.protocol_version(), ruvia::http_protocol_version::http3);
        EXPECT_EQ(uploaded.header("x-received-alt-used"), explicit_endpoint);
        const auto uploaded_body = (co_await uploaded.bytes()).value();
        EXPECT_TRUE(uploaded_body.text().starts_with("a.localhost|" + authority("a.localhost") + "|"));
    } catch (...) {
        failure = std::current_exception();
    }
    co_await owner.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

}  // namespace http3_resumption_test

TEST(Ruvia, http3_outbound_alt_svc_is_learned_and_used_per_route) {
    auto& server = http3_resumption_test::server::shared();
    ruvia::blocking_pool blocking;
    ruvia::worker_pool loops({.loop_count_ = 1, .blocking_pool_ = &blocking});
    loops.start();
    try {
        loops.loop(0).submit(http3_resumption_test::exercise_route_alt_svc(loops.loop(0), server.outbound_config(), server.enabled_tcp_port(), server.enabled_endpoint().port())).take_value().take_value();
    } catch (...) {
        loops.request_stop();
        loops.join();
        throw;
    }
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, http3_outbound_request_routes_send_their_authority_and_server_name_per_connection) {
    auto& server = http3_resumption_test::server::shared();
    ruvia::blocking_pool blocking;
    ruvia::worker_pool loops({.loop_count_ = 1, .blocking_pool_ = &blocking});
    loops.start();
    try {
        loops.loop(0).submit(http3_resumption_test::exercise_outbound_routes(loops.loop(0), server.outbound_config(), server.enabled_endpoint().port())).take_value().take_value();
    } catch (...) {
        loops.request_stop();
        loops.join();
        throw;
    }
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, http3_outbound_session_tickets_resume_only_their_route) {
    auto& server = http3_resumption_test::server::shared();
    ruvia::blocking_pool blocking;
    ruvia::worker_pool loops({.loop_count_ = 1, .blocking_pool_ = &blocking});
    loops.start();
    try {
        loops.loop(0).submit(http3_resumption_test::exercise_route_tickets(loops.loop(0), server.outbound_config(), server.enabled_endpoint().port())).take_value().take_value();
    } catch (...) {
        loops.request_stop();
        loops.join();
        throw;
    }
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, http3_outbound_idle_reconnect_serves_requests_and_bounds_425_retries) {
    const auto config = http3_resumption_test::server::shared().outbound_config();
    ruvia::blocking_pool blocking;
    ruvia::worker_pool loops({.loop_count_ = 1, .blocking_pool_ = &blocking});
    loops.start();
    try {
        auto loop = loops.loop(0);
        loop.submit(http3_resumption_test::exercise_outbound_resumption(loop, config)).take_value().take_value();
    } catch (...) {
        loops.request_stop();
        loops.join();
        throw;
    }
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, http3_outbound_consecutive_migrations_wait_for_connection_ids) {
    const auto config = http3_resumption_test::server::shared().outbound_config();
    ruvia::blocking_pool blocking;
    ruvia::worker_pool loops({.loop_count_ = 1, .blocking_pool_ = &blocking});
    loops.start();
    try {
        auto loop = loops.loop(0);
        loop.submit(http3_resumption_test::exercise_outbound_migration(loop, config)).take_value().take_value();
    } catch (...) {
        loops.request_stop();
        loops.join();
        throw;
    }
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, http3_outbound_migration_cancellation_and_deadlines_cover_path_validation) {
    auto& server = http3_resumption_test::server::shared();
    ruvia::blocking_pool blocking;
    for (int mode = 0; mode != 5; ++mode) {
        SCOPED_TRACE(mode);
        asio::io_context io;
        auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &blocking});
        auto root = attachment.loop().submit(http3_resumption_test::exercise_blocked_migration(attachment, server.outbound_config(), server.enabled_endpoint(), mode)).take_value();
        attachment.run();
        std::move(root).take_value();
    }
}

TEST(Ruvia, http3_resumes_tls_tickets_across_workers_with_early_data_negotiated) {
    const auto ticket = http3_resumption_test::ticket();
    EXPECT_TRUE(ticket.permits_early_data());
    // Fresh source ports distribute resumptions across the four workers;
    // all workers decrypt tickets using the listener's shared rotating keys.
    for (int attempt = 0; attempt < 8; ++attempt) {
        auto client = http3_resumption_test::server::shared().connect(true, &ticket, true);
        EXPECT_TRUE(client.early_data_attempted());
        const auto stream = client.start_early_request("GET", "/resumption/safe");
        const auto response = client.finish_response(stream);
        client.complete_handshake();
        EXPECT_TRUE(client.resumed());
        EXPECT_TRUE(client.early_data_accepted());
        EXPECT_TRUE(!client.early_data_rejected());
        EXPECT_EQ(response.status_, 200);
        EXPECT_EQ(response.body_, "early");
    }
}

TEST(Ruvia, http3_rejects_unsafe_zero_rtt_with_425_then_accepts_one_rtt) {
    const auto ticket = http3_resumption_test::ticket();
    const auto before = http3_resumption_test::unsafe_requests.load();
    auto client = http3_resumption_test::server::shared().connect(true, &ticket, true);
    const auto early = client.start_early_request("POST", "/resumption/unsafe");
    const auto rejected = client.finish_response(early);
    client.complete_handshake();
    EXPECT_TRUE(client.resumed());
    EXPECT_TRUE(client.early_data_accepted());
    EXPECT_EQ(rejected.status_, 425);
    EXPECT_EQ(http3_resumption_test::unsafe_requests.load(), before);
    const auto retried = client.request("POST", "/resumption/unsafe");
    EXPECT_EQ(retried.status_, 200);
    EXPECT_EQ(retried.body_, "unsafe-one-rtt");
    EXPECT_EQ(http3_resumption_test::unsafe_requests.load(), before + 1);
}

TEST(Ruvia, http3_misdirected_zero_rtt_request_preserves_421_over_425) {
    const auto ticket = http3_resumption_test::ticket();
    const auto before = http3_resumption_test::unsafe_requests.load();
    auto client = http3_resumption_test::server::shared().connect(true, &ticket, true);
    const auto misdirected_stream = client.start_early_request("POST", "/resumption/unsafe", {}, "unlisted.invalid");
    const auto misdirected = client.finish_response(misdirected_stream);
    client.complete_handshake();
    EXPECT_TRUE(client.resumed());
    EXPECT_TRUE(client.early_data_accepted());
    EXPECT_EQ(misdirected.status_, 421);
    EXPECT_EQ(http3_resumption_test::unsafe_requests.load(), before);
}

TEST(Ruvia, http3_default_listener_resumes_without_enabling_early_data) {
    const auto ticket = http3_resumption_test::ticket(false);
    EXPECT_TRUE(!ticket.permits_early_data());
    auto client = http3_resumption_test::server::shared().connect(false, &ticket, true);
    EXPECT_TRUE(client.resumed());
    EXPECT_TRUE(!client.early_data_attempted());
    EXPECT_TRUE(!client.early_data_accepted());
    const auto response = client.request("GET", "/resumption/safe");
    EXPECT_EQ(response.status_, 200);
    EXPECT_EQ(response.body_, "one-rtt");
}

TEST(Ruvia, http3_rejected_early_ticket_recovers_without_replaying_request) {
    const auto ticket = http3_resumption_test::ticket();
    auto client = http3_resumption_test::server::shared().connect(false, &ticket, true);
    const auto stream = client.start_request("GET", "/resumption/safe");
    client.complete_handshake();
    EXPECT_TRUE(!client.resumed());
    EXPECT_TRUE(client.early_data_attempted());
    EXPECT_TRUE(client.early_data_rejected());
    EXPECT_TRUE(!client.early_data_accepted());
    const auto rejected = client.finish_response(stream);
    EXPECT_EQ(rejected.status_, 0);
    EXPECT_TRUE(rejected.reset_error_.has_value());
    const auto response = client.request("GET", "/resumption/safe");
    EXPECT_EQ(response.status_, 200);
    EXPECT_EQ(response.body_, "one-rtt");
}

TEST(Ruvia, http3_udp_rebinding_preserves_the_connection_worker) {
    auto client = http3_resumption_test::server::shared().connect();
    const auto original = client.request("GET", "/resumption/worker");
    EXPECT_EQ(original.status_, 200);
    EXPECT_TRUE(!original.body_.empty());
    for (int attempt = 0; attempt < 16; ++attempt) {
        const auto port = client.local_port();
        client.rebind();
        EXPECT_TRUE(client.local_port() != port);
        const auto response = client.request("GET", "/resumption/worker");
        EXPECT_EQ(response.status_, 200);
        EXPECT_EQ(response.body_, original.body_);
        EXPECT_TRUE(!client.closed());
    }
}

TEST(Ruvia, http3_quic_stateless_reset_closes_client_and_enforces_size_bounds) {
    ruvia::test::tls_identity identity("localhost");
    ruvia::configure_http3_server_tls_context(*identity.context_.native_handle(), ruvia::http3_quic_early_data::disabled);
    in_memory_h3_pair pair(identity);
    pair.exchange();
    EXPECT_TRUE(pair.client().handshake_completed());
    EXPECT_TRUE(!pair.client().stateless_reset_received());

    const auto& token = pair.server_session().stateless_reset_token();
    std::array<std::uint8_t, 32> random_bytes{};
    EXPECT_TRUE(RAND_bytes(random_bytes.data(), static_cast<int>(random_bytes.size())) == 1);
    std::array<std::byte, 64> reset_packet{};
    // Packets of 21 bytes or less cannot form a valid Stateless Reset.
    EXPECT_EQ(ruvia::write_http3_quic_stateless_reset(token, std::as_bytes(std::span(random_bytes)), reset_packet, 21), std::size_t{0});
    const auto written = ruvia::write_http3_quic_stateless_reset(token, std::as_bytes(std::span(random_bytes)), reset_packet, 44);
    EXPECT_TRUE(written >= 22 && written <= 44);

    const auto status = pair.client().receive_datagram(pair.client_path_, NGTCP2_ECN_NOT_ECT, std::span<const std::byte>(reset_packet.data(), written), pair.now_);
    EXPECT_TRUE(status.status_ == ruvia::http3_quic_status::closed);
    EXPECT_TRUE(pair.client().closed());
    EXPECT_TRUE(pair.client().stateless_reset_received());
}

TEST(Ruvia, http3_retry_validates_client_address_and_stateless_reset_retires_unknown_short_packets) {
    auto retry_client = http3_resumption_test::server::shared().connect_retry();
    EXPECT_TRUE(retry_client.after_retry());
    const auto served = retry_client.request("GET", "/resumption/safe");
    EXPECT_EQ(served.status_, 200);
    EXPECT_EQ(served.body_, "one-rtt");

    // Capture the server-issued CID and its advertised stateless reset token,
    // close the connection, wait out the server's closing period, and verify
    // that a short-header packet for that retired CID elicits a Stateless Reset.
    const ngtcp2_cid server_cid = *ngtcp2_conn_get_dcid2(retry_client.native());
    const auto* params = ngtcp2_conn_get_remote_transport_params2(retry_client.native());
    EXPECT_TRUE(params != nullptr && params->stateless_reset_token_present != 0);
    std::array<std::uint8_t, NGTCP2_STATELESS_RESET_TOKENLEN> expected_token{};
    if (params != nullptr) {
        std::memcpy(expected_token.data(), params->stateless_reset_token, expected_token.size());
    }
    retry_client.close();

    asio::io_context io;
    asio::ip::udp::socket probe(io, asio::ip::udp::v4());
    probe.connect(http3_resumption_test::server::shared().retry_endpoint());
    probe.non_blocking(true);
    std::array<std::uint8_t, 48> short_packet{};
    EXPECT_TRUE(RAND_bytes(short_packet.data(), static_cast<int>(short_packet.size())) == 1);
    short_packet[0] = static_cast<std::uint8_t>(0x40U | (short_packet[0] & 0x3fU));
    std::memcpy(short_packet.data() + 1, server_cid.data, server_cid.datalen);

    std::array<std::uint8_t, 128> reply{};
    std::size_t reply_size = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
        std::error_code send_error;
        (void)probe.send(asio::buffer(short_packet), 0, send_error);
        std::error_code error;
        reply_size = probe.receive(asio::buffer(reply), 0, error);
        if (!error && reply_size >= 22) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_TRUE(reply_size >= 22 && reply_size < short_packet.size());
    if (reply_size >= NGTCP2_STATELESS_RESET_TOKENLEN) {
        EXPECT_TRUE(std::memcmp(reply.data() + reply_size - NGTCP2_STATELESS_RESET_TOKENLEN, expected_token.data(), expected_token.size()) == 0);
    }
}

TEST(Ruvia, http3_outbound_advertises_origins_and_reprioritizes_active_streams) {
    const auto config = http3_resumption_test::server::shared().outbound_config();
    const auto retry_config = http3_resumption_test::server::shared().retry_outbound_config();
    ruvia::blocking_pool blocking;
    ruvia::worker_pool loops({.loop_count_ = 1, .blocking_pool_ = &blocking});
    loops.start();
    try {
        auto loop = loops.loop(0);
        loop.submit(http3_resumption_test::exercise_outbound_features(loop, config, retry_config)).take_value().take_value();
    } catch (...) {
        loops.request_stop();
        loops.join();
        throw;
    }
    loops.request_stop();
    loops.join();
}

TEST(Ruvia, http3_outbound_concurrent_early_data_retry_and_goaway_drain_stress) {
    const auto config = http3_resumption_test::server::shared().outbound_config();
    const auto retry_config = http3_resumption_test::server::shared().retry_outbound_config();
    ruvia::blocking_pool blocking;
    ruvia::worker_pool loops({.loop_count_ = 4, .blocking_pool_ = &blocking});
    loops.start();
    try {
        std::vector<ruvia::root_task<void>> futures{};
        futures.reserve(4);
        for (std::size_t idx = 0; idx < 4; ++idx) {
            auto loop = loops.loop(idx);
            futures.push_back(loop.submit(http3_resumption_test::exercise_concurrent_early_data_and_retry_worker(loop, config, retry_config)).take_value());
        }
        for (auto& f : futures) {
            std::move(f).take_value();
        }
    } catch (...) {
        loops.request_stop();
        loops.join();
        throw;
    }
    loops.request_stop();
    loops.join();
}

namespace http3_resumption_test {

ruvia::task<void> exercise_continue_timeout_invalid_migration_and_zero_cid(ruvia::event_loop_ref loop, ruvia::http_client_config config, asio::ip::udp::endpoint server_endpoint) {
    {
        // Zero-length DCID and SCID QUIC v1 Long Header Initial datagram.
        asio::ip::udp::socket raw_udp(ruvia::asio_context(loop), asio::ip::udp::v4());
        std::array<std::uint8_t, 1200> zero_cid_initial{};
        zero_cid_initial[0] = 0xc0U;
        zero_cid_initial[4] = 0x01U;  // QUIC v1 (0x00000001)
        zero_cid_initial[5] = 0x00U;  // DCID len = 0
        zero_cid_initial[6] = 0x00U;  // SCID len = 0
        std::error_code send_error;
        (void)raw_udp.send_to(asio::buffer(zero_cid_initial), server_endpoint, 0, send_error);
        EXPECT_FALSE(send_error);
    }

    config.idle_timeout_ = 30s;
    config.http3_.enable_early_data_ = false;
    ruvia::http_client owner(loop, config);
    std::exception_ptr failure;
    try {
        auto client = owner.executor();
        auto upload = (co_await client.post("/resumption/route")
                           .upload({
                               .expectation_ = ruvia::http_client_request_expectation::continue_,
                               .continue_timeout_ = std::chrono::milliseconds(25),
                           }))
                          .value();
        EXPECT_TRUE((co_await upload.body().write(std::string_view("chunk-a"))).has_value());
        EXPECT_TRUE((co_await upload.body().write(std::string_view("chunk-b"))).has_value());
        EXPECT_TRUE((co_await upload.body().finish()).has_value());
        auto uploaded = (co_await upload.response()).value();
        EXPECT_TRUE(uploaded.ok());
        EXPECT_EQ(uploaded.protocol_version(), ruvia::http_protocol_version::http3);
        (void)co_await uploaded.bytes();

        EXPECT_THROW((void)ruvia::ip_address(std::string_view("127.0.0.1\0bad", 13)), std::invalid_argument);
        const auto family_mismatch = co_await client.migrate(ruvia::ip_address("::1"));
        EXPECT_FALSE(family_mismatch.has_value());
        if (!family_mismatch.has_value()) {
            EXPECT_EQ(family_mismatch.error().code(), ruvia::make_error_code(ruvia::http_client_errc::connect_failed));
        }

        auto follow_up = (co_await client.get("/resumption/safe").send()).value();
        EXPECT_TRUE(follow_up.ok());
        EXPECT_EQ(follow_up.protocol_version(), ruvia::http_protocol_version::http3);
        const auto follow_body = (co_await follow_up.bytes()).value();
        EXPECT_EQ(follow_body.text(), "one-rtt");
    } catch (...) {
        failure = std::current_exception();
    }
    co_await owner.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

}  // namespace http3_resumption_test

TEST(Ruvia, http3_outbound_continue_timeout_invalid_migration_ip_and_zero_cid_packet) {
    auto& shared_server = http3_resumption_test::server::shared();
    const auto config = shared_server.outbound_config();
    ruvia::blocking_pool blocking;
    ruvia::worker_pool loops({.loop_count_ = 1, .blocking_pool_ = &blocking});
    loops.start();
    try {
        auto loop = loops.loop(0);
        loop.submit(http3_resumption_test::exercise_continue_timeout_invalid_migration_and_zero_cid(loop, config, shared_server.enabled_endpoint())).take_value().take_value();
    } catch (...) {
        loops.request_stop();
        loops.join();
        throw;
    }
    loops.request_stop();
    loops.join();
}
