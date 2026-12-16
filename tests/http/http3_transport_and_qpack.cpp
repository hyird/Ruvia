#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "http/http3_fixture.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/http3_connection.h"
#include "ruvia/http3_quic_connection.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"

#if defined(RUVIA_ENABLE_HTTP2)
#include "http2_fixture.h"
#include "ruvia/http2_connection.h"
#endif

namespace {

using namespace ruvia::test::http3;

template <typename bytes_type>
constexpr bool can_read_http3_stream = requires(ruvia::http3_connection& connection, bytes_type&& bytes) { connection.read_stream(0, std::forward<bytes_type>(bytes), ruvia::http_stream_end::keep_open, 0); };

template <typename connection_type>
constexpr bool can_read_http3_stream_braced_bytes = requires(connection_type& connection) { connection.read_stream(0, {std::byte{1}, std::byte{2}}, ruvia::http_stream_end::keep_open, 0); };

// Received DATA credit is linear.
static_assert(!std::is_copy_constructible_v<ruvia::http_received_data_credit>);
static_assert(!std::is_copy_assignable_v<ruvia::http_received_data_credit>);
static_assert(!std::is_move_assignable_v<ruvia::http_received_data_credit>);
static_assert(std::is_nothrow_move_constructible_v<ruvia::http_received_data_credit>);
static_assert(!std::is_default_constructible_v<ruvia::http_received_data_credit>);

static_assert(can_read_http3_stream<std::vector<std::byte>&>);
static_assert(can_read_http3_stream<const std::vector<std::byte>&>);
static_assert(can_read_http3_stream<std::byte (&)[3]>);
static_assert(can_read_http3_stream<std::span<const std::byte>>);
static_assert(can_read_http3_stream<ruvia::borrowed_span<std::byte>>);
static_assert(!can_read_http3_stream<std::vector<std::byte>>);
static_assert(!can_read_http3_stream<const std::vector<std::byte>>);
static_assert(!can_read_http3_stream<std::initializer_list<std::byte>>);
static_assert(!can_read_http3_stream<std::initializer_list<std::byte>&>);
static_assert(!can_read_http3_stream_braced_bytes<ruvia::http3_connection>);

template <typename bytes_type>
constexpr bool can_read_http3_datagram = requires(ruvia::http3_connection& connection, bytes_type&& bytes) { connection.read_datagram(std::forward<bytes_type>(bytes)); };

template <typename connection_type>
constexpr bool can_read_http3_datagram_on = requires(connection_type&& connection, ruvia::byte_view bytes) { std::forward<connection_type>(connection).read_datagram(bytes); };

template <typename connection_type>
constexpr bool can_read_http3_datagram_braced_bytes = requires(connection_type& connection) { connection.read_datagram({std::byte{1}, std::byte{2}}); };

static_assert(can_read_http3_datagram<std::vector<std::byte>&>);
static_assert(can_read_http3_datagram<const std::vector<std::byte>&>);
static_assert(can_read_http3_datagram<std::byte (&)[3]>);
static_assert(can_read_http3_datagram<std::span<const std::byte>>);
static_assert(can_read_http3_datagram<ruvia::borrowed_span<std::byte>>);
static_assert(can_read_http3_datagram_on<ruvia::http3_connection&>);
static_assert(!can_read_http3_datagram_on<ruvia::http3_connection>);
static_assert(!can_read_http3_datagram<std::vector<std::byte>>);
static_assert(!can_read_http3_datagram<const std::vector<std::byte>>);
static_assert(!can_read_http3_datagram<std::initializer_list<std::byte>>);
static_assert(!can_read_http3_datagram<std::initializer_list<std::byte>&>);
static_assert(!can_read_http3_datagram_braced_bytes<ruvia::http3_connection>);

template <typename bytes_type>
constexpr bool can_decode_quic_initial_packet = requires(bytes_type&& bytes) { ruvia::decode_quic_initial_packet(std::forward<bytes_type>(bytes)); };

static_assert(can_decode_quic_initial_packet<ruvia::byte_view>);
static_assert(can_decode_quic_initial_packet<std::vector<std::byte>&>);
static_assert(can_decode_quic_initial_packet<const std::array<std::byte, 1200>&>);
static_assert(!can_decode_quic_initial_packet<std::vector<std::byte>>);
static_assert(!can_decode_quic_initial_packet<const std::vector<std::byte>>);
static_assert(!can_decode_quic_initial_packet<std::initializer_list<std::byte>>);

// RFC 9114 §8.1 reserves 0x1f * N + 0x21 for greasing; a receiver keeps the
// value and treats it as H3_NO_ERROR.
constexpr auto reserved_error = static_cast<ruvia::http3_error_code>(0x1f * 7 + 0x21);

[[nodiscard]] bool submit_post(http3_peers& peers, ruvia::http_stream_id stream_id, std::string_view content) {
    return peers.client_.submit_request_head(stream_id, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::known_length(content.size())}) == ruvia::http_submit_status::accepted && peers.client_.submit_data(stream_id, content).consumed_bytes_ == content.size() && peers.client_.finish_stream(stream_id) == ruvia::http_finish_status::accepted;
}

}  // namespace

TEST(Ruvia, http3_transport_offsets_reject_unaccepted_bytes_without_losing_output) {
    http3_peers peers({.qpack_max_dtable_capacity_ = 0});
    http3_event_log server;
    http3_event_log client;
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(peers.client_.submit_request_head(0, get_request_head), ruvia::http_submit_status::accepted);
    ruvia::http3_stream_output output;
    ASSERT_EQ(peers.client_.peek_output(1, output).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(output.stream_id_, 0U);
    ASSERT_EQ(output.byte_size(), 1U);
    ASSERT_FALSE(output.fin_);
    EXPECT_EQ(peers.client_.commit_output(4, 1), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(peers.client_.commit_output(0, 2), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(peers.client_.acknowledge_output(0, 1), ruvia::http3_transport_status::invalid_state);

    const auto first_byte = output.buffers_.front();
    ASSERT_EQ(peers.client_.commit_output(0, 1), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.read_stream(0, first_byte, ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
    EXPECT_EQ(peers.client_.commit_output(0, 1), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(peers.client_.acknowledge_output(0, 2), ruvia::http3_transport_status::invalid_state);
    ASSERT_EQ(peers.client_.acknowledge_output(0, 1), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_EQ(server.headers_.size(), 1U);
    EXPECT_EQ(server.headers_.front().field(":path"), "/resource");
    EXPECT_TRUE(server.ended(0));
}

TEST(Ruvia, http3_output_flushed_waits_for_data_and_reoffers_uncommitted_fin) {
    http3_peers peers;
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
    ASSERT_TRUE(peers.client_.output_flushed(0));
    ASSERT_EQ(peers.client_.submit_data(0, "content").status_, ruvia::http_data_submit_status::complete);
    EXPECT_FALSE(peers.client_.output_flushed(0));
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(0), "content");
    EXPECT_TRUE(peers.client_.output_flushed(0));

    ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
    EXPECT_FALSE(peers.client_.output_flushed(0));
    ruvia::http3_stream_output output;
    ASSERT_EQ(peers.client_.peek_output(0, output).status_, ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(output.fin_);
    ASSERT_EQ(output.stream_id_, 0U);
    ASSERT_EQ(output.byte_size(), 0U);
    EXPECT_FALSE(peers.client_.output_flushed(0));

    ASSERT_EQ(peers.client_.block_stream(0), ruvia::http3_transport_status::accepted);
    EXPECT_EQ(peers.client_.peek_output(0, output).status_, ruvia::http3_transport_status::would_block);
    ASSERT_EQ(peers.client_.unblock_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.ended(0));
    EXPECT_TRUE(peers.client_.output_flushed(0));
}

TEST(Ruvia, http3_pending_fins_survive_interleaved_credit_reset_and_retirement) {
    http3_peers peers;
    http3_event_log server;
    auto& client = peers.client_;
    ruvia::http3_stream_output output;
    constexpr std::size_t stream_count = 12;
    constexpr ruvia::http_stream_id last = (stream_count - 1) * 4;
    for (ruvia::http_stream_id id = 0; id <= last; id += 4) {
        ASSERT_TRUE(peers.send_request(id, get_request_head, false, server));
        ASSERT_EQ(client.finish_stream(id), ruvia::http_finish_status::accepted);
        ASSERT_EQ(client.peek_output(0, output).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(output.stream_id_, id);
        ASSERT_TRUE(output.fin_);
        ASSERT_EQ(client.block_stream(id), ruvia::http3_transport_status::accepted);
    }
    EXPECT_EQ(client.peek_output(0, output).status_, ruvia::http3_transport_status::would_block);
    for (ruvia::http_stream_id id = 0; id <= last; id += 4) {
        ASSERT_EQ(client.unblock_stream(id), ruvia::http3_transport_status::accepted);
    }
    ASSERT_EQ(client.peek_output(0, output).status_, ruvia::http3_transport_status::accepted);
    const auto deferred = output.stream_id_;
    ASSERT_EQ(client.block_stream(deferred), ruvia::http3_transport_status::accepted);
    EXPECT_EQ(client.commit_output(deferred, 0), ruvia::http3_transport_status::invalid_state);

    const auto reset = deferred == 16 ? 20U : 16U;
    const auto retired = deferred == last ? last - 4 : last;
    ASSERT_EQ(client.shutdown_stream_write(reset), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(client.close_stream(retired, std::nullopt, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    for (ruvia::http_stream_id id = 0; id <= last; id += 4) {
        EXPECT_EQ(server.ended(id), id != deferred && id != reset && id != retired);
    }
    EXPECT_FALSE(client.output_flushed(deferred));
    ASSERT_EQ(client.unblock_stream(deferred), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.ended(deferred));
    EXPECT_TRUE(client.output_flushed(deferred));
    EXPECT_EQ(server.ends_.size(), stream_count - 2);
}

TEST(Ruvia, http3_critical_stream_termination_is_a_connection_error) {
    http3_peers peers;
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_TRUE(peers.server_.peer_settings());
    constexpr auto error = ruvia::http3_error_code::closed_critical_stream;
    EXPECT_EQ(peers.server_.shutdown_stream_read(2, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::protocol_error);
    EXPECT_EQ(peers.server_.connection_error(), error);
    EXPECT_FALSE(peers.server_.next_event());
    EXPECT_EQ(peers.client_.shutdown_stream_write(2, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::protocol_error);
    ruvia::http3_stream_output output;
    const auto result = peers.client_.peek_output(64, output);
    EXPECT_EQ(result.status_, ruvia::http3_transport_status::closed);
    EXPECT_EQ(result.error_code_, error);
}

TEST(Ruvia, http3_qpack_deferred_data_is_owned_when_direct_data_is_borrowed) {
    http3_peers peers;
    http3_event_log server;
    http3_event_log client;
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_TRUE(peers.to_client(client));
    const auto upload = ruvia::http_request_head_view{
        .method_ = "POST",
        .authority_ = "qpack-deferred.example",
        .target_ = "/upload",
        .content_ = ruvia::http_request_content_plan::streaming(),
    };
    ASSERT_EQ(peers.client_.submit_request_head(0, upload), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_data(0, "deferred").status_, ruvia::http_data_submit_status::complete);

    // Deliver request-stream bytes ahead of the QPACK encoder stream. QUIC
    // orders bytes within a stream, but not relative to another stream.
    constexpr ruvia::http_stream_id client_encoder = 6;
    std::vector<std::byte> encoder_bytes;
    bool delivered_request = false;
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        ruvia::http3_stream_output output;
        const auto result = peers.client_.peek_output(1024, output);
        if (result.status_ == ruvia::http3_transport_status::would_block) {
            break;
        }
        ASSERT_EQ(result.status_, ruvia::http3_transport_status::accepted);
        const auto size = output.byte_size();
        ASSERT_EQ(peers.client_.commit_output(output.stream_id_, size), ruvia::http3_transport_status::accepted);
        std::vector<std::byte> bytes;
        for (const auto buffer : std::span(output.buffers_).first(output.buffer_count_)) {
            bytes.insert(bytes.end(), buffer.begin(), buffer.end());
        }
        if (output.stream_id_ == client_encoder) {
            encoder_bytes.insert(encoder_bytes.end(), bytes.begin(), bytes.end());
        } else {
            ASSERT_EQ(output.stream_id_, 0U);
            ASSERT_EQ(peers.server_.read_stream(0, bytes, ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
            delivered_request = true;
        }
        ASSERT_EQ(peers.client_.acknowledge_output(output.stream_id_, size), ruvia::http3_transport_status::accepted);
    }
    ASSERT_TRUE(delivered_request);
    ASSERT_FALSE(encoder_bytes.empty());
    ASSERT_FALSE(peers.server_.next_event());
    ASSERT_EQ(peers.server_.read_stream(client_encoder, encoder_bytes, ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
    std::string data;
    while (auto event = peers.server_.next_event()) {
        if (const auto* body = event->data()) {
            ASSERT_TRUE(body->owns_bytes());
            data.append(body->text());
        }
    }
    EXPECT_EQ(data, "deferred");

    ASSERT_EQ(peers.client_.submit_data(0, "direct", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
    ASSERT_TRUE(peers.to_server([&](const ruvia::http3_event& event) {
        if (const auto* body = event.data()) {
            EXPECT_FALSE(body->owns_bytes());
        }
        server(event);
    }));
    EXPECT_EQ(server.data(0), "direct");
    EXPECT_TRUE(server.ended(0));
}

TEST(Ruvia, http3_transport_feedback_blocks_and_resumes_request_output) {
    http3_peers peers;
    http3_event_log received;
    ASSERT_TRUE(peers.to_server(received));
    ASSERT_TRUE(peers.to_client(received));
    ASSERT_EQ(peers.client_.submit_request_head(0, get_request_head), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.block_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_server(received));
    EXPECT_TRUE(received.headers_.empty());
    ASSERT_EQ(peers.client_.unblock_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_server(received));
    ASSERT_EQ(received.headers_.size(), std::size_t{1});
    EXPECT_EQ(received.headers_[0].stream_id_, 0);
    EXPECT_TRUE(received.ended(0));
}

TEST(Ruvia, http3_transport_feedback_preserves_direction_and_peer_error) {
    for (const bool receive_reset : {false, true}) {
        SCOPED_TRACE(receive_reset);
        http3_peers peers;
        http3_event_log received;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, received));
        auto& connection = peers.client_;
        const auto status = receive_reset ? connection.shutdown_stream_read(0, ruvia::http3_error_code::request_cancelled) : connection.shutdown_stream_write(0, ruvia::http3_error_code::request_cancelled);
        ASSERT_EQ(status, ruvia::http3_transport_status::accepted);
        auto event = connection.next_event();
        ASSERT_TRUE(event.has_value());
        const auto* action = event->transport_action();
        ASSERT_NE(action, nullptr);
        EXPECT_EQ(action->origin(), ruvia::http3_transport_action_origin::peer);
        EXPECT_EQ(action->stream_id(), 0);
        EXPECT_EQ(action->error(), ruvia::http3_error_code::request_cancelled);
        EXPECT_EQ(action->action(), receive_reset ? ruvia::http3_transport_action::reset_stream : ruvia::http3_transport_action::stop_sending);
        if (receive_reset) {
            EXPECT_EQ(connection.finish_stream(0), ruvia::http_finish_status::accepted);
        } else {
            EXPECT_EQ(connection.finish_stream(0), ruvia::http_finish_status::closed);
            ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
            http3_event_log response;
            ASSERT_TRUE(peers.to_client(response));
            EXPECT_TRUE(response.ended(0));
        }
        ASSERT_EQ(connection.shutdown_stream_read(0), ruvia::http3_transport_status::accepted);
        EXPECT_FALSE(connection.next_event().has_value());
        EXPECT_EQ(connection.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    }
}

TEST(Ruvia, http3_nghttp3_client_server_exchange_headers_and_stream_end) {
    http3_peers peers;

    const std::array fields{ruvia::http_header_view{"X-Empty", std::string_view{}}, ruvia::http_header_view{"x-literal", "one"}, ruvia::http_header_view{"X-Another-Field", "two"}};
    auto head = get_request_head;
    head.headers_ = fields;
    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, head, true, request));
    EXPECT_EQ(request.headers_.size(), std::size_t{1});
    if (request.headers_.size() != 1) {
        return;
    }
    EXPECT_EQ(request.headers_[0].stream_id_, ruvia::http_stream_id{0});
    // Four pseudo-fields, Host from :authority, and the submitted fields.
    EXPECT_EQ(request.headers_[0].fields_.size(), 5U + fields.size());
    EXPECT_TRUE(request.headers_[0].stream_ended_);
    EXPECT_TRUE(request.headers_[0].field(":path") == std::string_view("/resource"));
    EXPECT_TRUE(request.headers_[0].field("host") == std::string_view("example.test"));
    EXPECT_EQ(request.headers_[0].field("x-empty"), "");
    EXPECT_EQ(request.headers_[0].field("x-literal"), "one");
    EXPECT_EQ(request.headers_[0].field("x-another-field"), "two");
    EXPECT_TRUE(request.ended(0));
    // A message without a trailer section ends with an empty one.
    EXPECT_TRUE(request.end(0) != nullptr && request.end(0)->trailers_.empty());
    EXPECT_EQ(request.sequence_, std::string("HE"));

    EXPECT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
    http3_event_log response;
    EXPECT_TRUE(peers.to_client(response));
    EXPECT_EQ(response.headers_.size(), std::size_t{1});
    if (response.headers_.size() != 1) {
        return;
    }
    EXPECT_EQ(response.headers_[0].stream_id_, ruvia::http_stream_id{0});
    EXPECT_TRUE(response.headers_[0].field("server") == "ruvia");
    EXPECT_TRUE(response.headers_[0].stream_ended_);
    EXPECT_TRUE(response.headers_[0].status_ && response.headers_[0].status_->value() == 204);
    EXPECT_TRUE(response.ended(0));
    EXPECT_EQ(response.sequence_, std::string("HE"));
}

TEST(Ruvia, http3_no_content_response_completes_at_separate_fin) {
    http3_peers peers;
    http3_event_log request;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
    ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());

    http3_event_log response;
    std::optional<ruvia::http_stream_id> withheld_fin;
    ASSERT_TRUE(relay_http3(peers.server_, peers.client_, response, peers.timestamp_, nullptr, 64 * 1024, &withheld_fin));
    ASSERT_EQ(withheld_fin, ruvia::http_stream_id{0});
    ASSERT_EQ(response.sequence_, "H");
    const auto& head = response.headers_.front();
    EXPECT_EQ(head.stream_id_, 0u);
    ASSERT_TRUE(head.status_.has_value());
    EXPECT_EQ(head.status_->status(), ruvia::http_status::no_content);
    EXPECT_FALSE(head.stream_ended_);

    ASSERT_EQ(receive_http3_wire(peers.client_, *withheld_fin, {}, true, peers.timestamp_, response).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(response.sequence_, "HE");
    EXPECT_EQ(response.ends_.front().stream_id_, 0u);
    ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);

    ASSERT_TRUE(peers.send_request(4, {.authority_ = "example.test", .target_ = "/next"}, true, request));
    ruvia::http_response next;
    next.body("next page");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, next);
    ASSERT_TRUE(peers.server_.submit_response_head(4, next, plan).has_value());
    ASSERT_EQ(peers.server_.submit_data(4, next.body()).consumed_bytes_, next.body().size());
    ASSERT_EQ(peers.server_.finish_stream(4), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(response));
    EXPECT_EQ(response.sequence_, "HEHDE");
    EXPECT_EQ(response.data(4), "next page");
    EXPECT_TRUE(response.ended(4));
}

TEST(Ruvia, http3_received_data_credit_returns_once_when_released) {
    http3_credit_sink sink;
    http3_peers peers({.own_data_events_ = true, .received_data_credit_sink_ = &http3_credit_sink::record, .received_data_credit_context_ = &sink});
    ASSERT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming()}) == ruvia::http_submit_status::accepted);
    std::vector<ruvia::http_stream_data_event> chunks;
    bool ended = false;
    for (const std::string_view chunk : {"abc", "de"}) {
        ASSERT_EQ(peers.client_.submit_data(0, chunk).consumed_bytes_, chunk.size());
        ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
            if (auto* data = event.data()) {
                chunks.push_back(std::move(*data));
            } else if (event.message_end()) {
                ended = true;
            }
        }));
    }
    EXPECT_FALSE(ended);
    ASSERT_EQ(peers.client_.finish_request(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
        if (const auto* end = event.message_end()) {
            EXPECT_EQ(end->stream_id(), 0u);
            EXPECT_TRUE(end->trailers().empty());
            ended = true;
        }
    }));
    EXPECT_TRUE(ended);
    std::vector<ruvia::http_received_data_credit> credits;
    std::string body;
    for (auto& chunk : chunks) {
        body.append(chunk.text());
        credits.push_back(std::move(chunk).take_credit());
        EXPECT_FALSE(std::move(chunk).take_credit().valid());
    }
    EXPECT_EQ(body, "abcde");
    ASSERT_EQ(credits.size(), std::size_t{2});
    EXPECT_TRUE(sink.returned_.empty());
    credits[0].merge(std::move(credits[1]));
    EXPECT_FALSE(credits[1].valid());
    EXPECT_TRUE(sink.returned_.empty());
    EXPECT_TRUE(ruvia::test::throws_on([&] {
        credits[0].merge(std::move(credits[1]));
    }));
    auto moved = std::move(credits[0]);
    EXPECT_FALSE(credits[0].valid());
    credits.clear();
    EXPECT_TRUE(sink.returned_.empty());
    {
        const auto released = std::move(moved);
    }
    ASSERT_EQ(sink.returned_.size(), std::size_t{1});
    EXPECT_EQ(sink.returned_[0], (std::pair<ruvia::http_stream_id, std::size_t>{0, 5}));
}

TEST(Ruvia, http3_peer_stop_during_delivery_follows_all_queued_owned_data) {
    http3_credit_sink sink;
    http3_peers peers({.own_data_events_ = true, .received_data_credit_sink_ = &http3_credit_sink::record, .received_data_credit_context_ = &sink});
    http3_event_log log;
    ASSERT_TRUE(peers.send_request(0, {.method_ = "POST", .authority_ = "example.test"}, false, log));
    auto& server = peers.server_;
    std::string wire;
    append_http3_wire_frame(wire, 0, "one");
    append_http3_wire_frame(wire, 0, "two");
    append_http3_wire_frame(wire, 0, "three");
    ASSERT_EQ(server.read_stream(0, ruvia::as_bytes(wire), ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
    std::ranges::fill(wire, 'x');
    auto held = server.next_event();
    ASSERT_TRUE(held && held->data());
    EXPECT_EQ(held->data()->text(), "one");
    ASSERT_EQ(server.shutdown_stream_write(0, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
    for (const auto expected : {"two", "three"}) {
        const auto chunk = server.next_event();
        ASSERT_TRUE(chunk && chunk->data());
        EXPECT_EQ(chunk->data()->text(), expected);
    }
    EXPECT_EQ(sink.total(0), 8U);
    const auto stop = server.next_event();
    ASSERT_TRUE(stop && stop->transport_action());
    EXPECT_EQ(stop->transport_action()->action(), ruvia::http3_transport_action::stop_sending);
    EXPECT_EQ(stop->transport_action()->origin(), ruvia::http3_transport_action_origin::peer);
    EXPECT_FALSE(server.next_event());
    held.reset();
    EXPECT_EQ(sink.total(0), 11U);
}

TEST(Ruvia, http3_received_data_credits_of_different_streams_do_not_merge) {
    http3_credit_sink sink;
    std::optional<ruvia::http_received_data_credit> first;
    std::optional<ruvia::http_received_data_credit> second;
    {
        http3_peers peers({.received_data_credit_sink_ = &http3_credit_sink::record, .received_data_credit_context_ = &sink});
        ASSERT_TRUE(submit_post(peers, 0, "ab"));
        ASSERT_TRUE(submit_post(peers, 4, "cde"));
        ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
            if (auto* data = event.data()) {
                (data->stream_id() == 0 ? first : second).emplace(std::move(*data).take_credit());
            }
        }));
        ASSERT_TRUE(first.has_value() && second.has_value());
        EXPECT_TRUE(ruvia::test::throws_on([&] {
            first->merge(std::move(*second));
        }));
        EXPECT_TRUE(first->valid() && second->valid());
        first.reset();
        EXPECT_EQ(sink.total(0), std::size_t{2});
        EXPECT_EQ(sink.total(4), std::size_t{0});
    }
    // A credit that outlives its codec returns nothing.
    second.reset();
    EXPECT_EQ(sink.total(4), std::size_t{0});
}

#if defined(RUVIA_ENABLE_HTTP2)
namespace {

// One server-side HTTP/2 POST carrying `body` in a single DATA frame; returns
// that DATA event's credit.
[[nodiscard]] ruvia::http_received_data_credit http2_data_credit(std::string_view body) {
    auto wire = ruvia::test::http2::client_preface();
    ruvia::test::http2::append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 1, ruvia::test::http2::request_block("POST", "/upload"));
    ruvia::test::http2::append_frame(wire, ruvia::http2_frame_type::data, 0x1, 1, body);
    auto server = ruvia::http2_connection::server({});
    if (server.feed(wire) != ruvia::http2_feed_status::accepted) {
        throw std::logic_error("HTTP/2 test request was rejected");
    }
    while (auto event = server.next_event()) {
        if (auto* data = event->data()) {
            return std::move(*data).take_credit();
        }
    }
    throw std::logic_error("HTTP/2 test request carried no DATA");
}

}  // namespace

TEST(Ruvia, http_received_data_credits_of_different_protocols_do_not_merge) {
    auto h2_credit = http2_data_credit("xy");
    ASSERT_TRUE(h2_credit.valid());
    http3_peers peers;
    ASSERT_TRUE(submit_post(peers, 0, "ab"));
    std::optional<ruvia::http_received_data_credit> h3_credit;
    ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
        if (auto* data = event.data()) {
            h3_credit.emplace(std::move(*data).take_credit());
        }
    }));
    ASSERT_TRUE(h3_credit && h3_credit->valid());
    EXPECT_THROW(h3_credit->merge(std::move(h2_credit)), std::logic_error);
    EXPECT_TRUE(h3_credit->valid() && h2_credit.valid());
}
#endif

TEST(Ruvia, http3_data_event_move_assignment_returns_the_target_credit) {
    http3_credit_sink sink;
    http3_peers peers({.own_data_events_ = true, .received_data_credit_sink_ = &http3_credit_sink::record, .received_data_credit_context_ = &sink});
    ASSERT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming()}) == ruvia::http_submit_status::accepted);
    std::optional<ruvia::http_stream_data_event> retained;
    for (const std::string_view chunk : {"abc", "de"}) {
        ASSERT_EQ(peers.client_.submit_data(0, chunk).consumed_bytes_, chunk.size());
        ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
            if (auto* data = event.data()) {
                if (retained) {
                    *retained = std::move(*data);
                } else {
                    retained.emplace(std::move(*data));
                }
            }
        }));
    }
    ASSERT_TRUE(retained.has_value());
    EXPECT_EQ(retained->text(), "de");
    EXPECT_EQ(sink.total(0), std::size_t{3});
    retained.reset();
    EXPECT_EQ(sink.total(0), std::size_t{5});
}

TEST(Ruvia, http3_nghttp3_streaming_body_is_owned_until_acknowledged) {
    http3_peers peers({.own_data_events_ = true});

    constexpr std::array fields{ruvia::http_header_view{"Content-Type", "application/octet-stream"}};
    EXPECT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .headers_ = fields, .content_ = ruvia::http_request_content_plan::known_length(3)}) == ruvia::http_submit_status::accepted);
    const auto submitted = peers.client_.submit_data(0, "abc");
    EXPECT_TRUE(submitted.status_ == ruvia::http_data_submit_status::complete);
    EXPECT_EQ(submitted.consumed_bytes_, std::size_t{3});
    EXPECT_TRUE(peers.client_.finish_stream(0) == ruvia::http_finish_status::accepted);

    // The relay scrubs every delivered input buffer, so owned DATA is the
    // only way the payload can still read "abc" after delivery.
    std::optional<ruvia::http_stream_data_event> retained;
    http3_event_log request;
    EXPECT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
        request(event);
        if (auto* data = event.data()) {
            retained.emplace(std::move(*data));
        }
    }));

    EXPECT_EQ(request.headers_.size(), std::size_t{1});
    EXPECT_TRUE(retained.has_value() && retained->stream_id() == 0 && retained->text() == "abc");
    EXPECT_EQ(request.data(0), std::string("abc"));
    EXPECT_TRUE(request.ended(0));
    EXPECT_EQ(request.sequence_, std::string("HDE"));
}

// A request stream that QUIC reports closed is published once, with the
// application error code only when the closure carried one.
TEST(Ruvia, http3_close_stream_publishes_stream_close_event) {
    http3_peers peers;

    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));
    EXPECT_TRUE(peers.send_request(4, get_request_head, true, request));
    EXPECT_TRUE(request.ended(0) && request.ended(4));
    EXPECT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
    http3_event_log response;
    EXPECT_TRUE(peers.to_client(response));
    EXPECT_TRUE(response.ended(0));

    // Clean FIN+FIN retirement publishes no stream_closed event, matching HTTP/2.
    EXPECT_TRUE(peers.server_.close_stream(0, std::nullopt, std::nullopt) == ruvia::http3_transport_status::accepted);
    http3_event_log closed;
    while (auto event = peers.server_.next_event()) {
        closed(*event);
    }
    EXPECT_TRUE(closed.closes_.empty());

    // An abnormal close publishes stream_closed with its exact wire error code
    // (RFC 9114 §9) and initiating source.
    EXPECT_TRUE(peers.server_.close_stream(4, reserved_error, std::nullopt) == ruvia::http3_transport_status::accepted);
    closed.clear();
    while (auto event = peers.server_.next_event()) {
        closed(*event);
    }
    EXPECT_EQ(closed.closes_.size(), std::size_t{1});
    if (closed.closes_.size() == 1) {
        EXPECT_EQ(closed.closes_[0].stream_id(), ruvia::http_stream_id{4});
        EXPECT_EQ(closed.closes_[0].try_http3_error(), std::nullopt);
        EXPECT_EQ(closed.closes_[0].error_code(), std::uint64_t{0x1f * 7 + 0x21});
        EXPECT_EQ(closed.closes_[0].source(), ruvia::http_stream_close_source::peer);
    }
    EXPECT_EQ(closed.sequence_, std::string("C"));

    // A closed stream accepts no further response.
    EXPECT_FALSE(submit_no_content_response(peers.server_, 0).has_value());
}

TEST(Ruvia, http3_drain_and_request_submission_require_bound_control_streams) {
    http3_peers peers({}, {}, http3_peers::control_streams::unbound);
    EXPECT_EQ(peers.client_.begin_drain(), ruvia::http_submit_status::invalid_state);
    EXPECT_EQ(peers.server_.begin_drain(), ruvia::http_submit_status::invalid_state);
    EXPECT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::invalid_state);
    EXPECT_EQ(peers.client_.submit_request_head(0, get_request_head), ruvia::http_submit_status::invalid_state);
    peers.bind();
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    EXPECT_TRUE(server.ended(0));
    EXPECT_EQ(peers.server_.begin_drain(), ruvia::http_submit_status::accepted);
    EXPECT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
}

// RFC 9114 §5.2 graceful shutdown: the notice still admits in-flight
// requests, the final GOAWAY names the first unprocessed request stream, and
// both server and client report symmetric drain_final() / drained() states.
TEST(Ruvia, http3_server_drain_sends_notice_then_final_goaway) {
    http3_peers peers;

    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));
    EXPECT_TRUE(request.ended(0));

    EXPECT_FALSE(peers.server_.draining());
    EXPECT_FALSE(peers.server_.local_draining());
    EXPECT_FALSE(peers.server_.peer_draining());
    EXPECT_TRUE(peers.server_.begin_drain() == ruvia::http_submit_status::accepted);
    EXPECT_TRUE(peers.server_.draining());
    EXPECT_TRUE(peers.server_.local_draining());
    EXPECT_FALSE(peers.server_.peer_draining());
    EXPECT_FALSE(peers.server_.drain_final());
    EXPECT_FALSE(peers.server_.drained());
    http3_event_log client;
    EXPECT_TRUE(peers.to_client(client));
    // A received GOAWAY transitions the peer into peer_draining() and
    // drain_final(), matching HTTP/2.
    EXPECT_TRUE(peers.client_.draining());
    EXPECT_FALSE(peers.client_.local_draining());
    EXPECT_TRUE(peers.client_.peer_draining());
    EXPECT_TRUE(peers.client_.drain_final());
    EXPECT_FALSE(peers.client_.drained());
    // The shutdown notice leaves the already admitted stream 0 unaffected.
    EXPECT_EQ(client.goaways_.size(), std::size_t{1});
    EXPECT_TRUE(!client.goaways_.empty() && !client.goaways_[0].has_value());
    EXPECT_TRUE(client.unprocessed_.empty());
    EXPECT_EQ(peers.client_.submit_request_head(4, get_request_head), ruvia::http_submit_status::closed);

    EXPECT_TRUE(peers.server_.finish_drain() == ruvia::http_submit_status::accepted);
    EXPECT_TRUE(peers.server_.drain_final());
    EXPECT_FALSE(peers.server_.drained());
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.goaways_.size(), std::size_t{2});
    EXPECT_TRUE(client.goaways_.size() == 2 && client.goaways_[1] == std::optional<ruvia::http_stream_id>(4));
    EXPECT_TRUE(client.unprocessed_.empty());
    // Stream 0 was admitted before the final GOAWAY and remains open.
    EXPECT_FALSE(peers.server_.drained());

    EXPECT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.ended(0));
    EXPECT_FALSE(peers.server_.drained());

    EXPECT_TRUE(peers.server_.close_stream(0, std::nullopt, std::nullopt) == ruvia::http3_transport_status::accepted);
    while (auto event = peers.server_.next_event()) {
        (void)event;
    }
    EXPECT_TRUE(peers.server_.drained());
    EXPECT_TRUE(peers.client_.close_stream(0, std::nullopt, std::nullopt) == ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(peers.client_.drained());
    // A repeated final drain is idempotent.
    EXPECT_TRUE(peers.server_.finish_drain() == ruvia::http_submit_status::accepted);
    EXPECT_TRUE(peers.server_.drain_final());
}

TEST(Ruvia, http3_server_receiving_client_goaway_queues_final_goaway_and_stops_admitting_streams) {
    http3_peers peers;

    http3_event_log server_events;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server_events));
    EXPECT_TRUE(server_events.ended(0));

    ruvia::http_response response;
    response.body("hello");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    ASSERT_TRUE(peers.server_.submit_response_head(0, response, plan).has_value());
    ASSERT_EQ(peers.server_.submit_data(0, "he").consumed_bytes_, 2U);
    http3_event_log client_events;
    ASSERT_TRUE(peers.to_client(client_events));
    ASSERT_EQ(client_events.sequence_, "HD");
    EXPECT_EQ(client_events.data(0), "he");

    // Client initiates graceful drain (GOAWAY push_id=0).
    ASSERT_EQ(peers.client_.begin_drain(), ruvia::http_submit_status::accepted);
    EXPECT_TRUE(peers.client_.local_draining());
    EXPECT_TRUE(peers.client_.drain_final());
    // No new requests once local drain begins, even before the server replies.
    ASSERT_EQ(peers.client_.submit_request_head(4, get_request_head), ruvia::http_submit_status::closed);
    ASSERT_TRUE(peers.to_server(server_events));
    EXPECT_EQ(server_events.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{0}));
    EXPECT_FALSE(server_events.names_message(4));

    EXPECT_FALSE(peers.server_.local_draining());
    EXPECT_TRUE(peers.server_.peer_draining());
    EXPECT_TRUE(peers.server_.drain_final());
    EXPECT_FALSE(peers.server_.drained());

    // Server automatically queued its directional final GOAWAY(4) without round-trip.
    ASSERT_TRUE(peers.to_client(client_events));
    ASSERT_EQ(client_events.goaways_.size(), std::size_t{1});
    EXPECT_EQ(client_events.goaways_[0], std::optional<ruvia::http_stream_id>(4));

    ASSERT_EQ(peers.server_.submit_data(0, "llo").consumed_bytes_, 3U);
    ASSERT_TRUE(peers.to_client(client_events));
    EXPECT_EQ(client_events.data(0), "hello");
    EXPECT_FALSE(client_events.ended(0));
    ASSERT_EQ(peers.server_.finish_stream(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(client_events));
    EXPECT_TRUE(client_events.ended(0));
    EXPECT_EQ(client_events.sequence_, "HDGDE");
    EXPECT_TRUE(client_events.unprocessed_.empty());
    EXPECT_FALSE(peers.client_.drained());
    ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(peers.client_.drained());
    EXPECT_EQ(peers.client_.submit_request_head(4, get_request_head), ruvia::http_submit_status::closed);
    ASSERT_EQ(peers.server_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    while (peers.server_.next_event()) {
    }
    EXPECT_TRUE(peers.server_.drained());
}

TEST(Ruvia, http3_client_goaway_preserves_decreasing_push_ids) {
    http3_peers peers;
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    server.clear();

    // A peer may tighten its push cutoff, using IDs that are not request
    // stream IDs. Only the maximum push ID is the shutdown notice.
    constexpr auto notice = (ruvia::http_stream_id{1} << 62) - 1;
    for (const auto push_id : {notice, notice - 1, notice - 3, ruvia::http_stream_id{0}}) {
        std::string payload;
        append_quic_varint(payload, push_id);
        std::string frame;
        append_http3_wire_frame(frame, 0x7, payload);
        ASSERT_EQ(receive_http3_wire(peers.server_, 2, frame, false, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
    }
    EXPECT_EQ(server.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{std::nullopt, notice - 1, notice - 3, 0}));
    EXPECT_EQ(server.sequence_, "GGGG");

    // Rejecting pushes does not cancel an accepted request, even at push ID 0.
    ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{4}));
    EXPECT_TRUE(client.ended(0));
}

TEST(Ruvia, http3_peer_termination_keeps_unknown_error_codes) {
    for (const bool receive_reset : {false, true}) {
        SCOPED_TRACE(receive_reset);
        http3_peers peers;
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
        // The server sees the client's RESET_STREAM or STOP_SENDING.
        const auto status = receive_reset ? peers.server_.shutdown_stream_read(0, reserved_error) : peers.server_.shutdown_stream_write(0, reserved_error);
        ASSERT_EQ(status, ruvia::http3_transport_status::accepted);
        http3_event_log log;
        while (auto event = peers.server_.next_event()) {
            log(*event);
        }
        ASSERT_EQ(log.transport_actions_.size(), std::size_t{1});
        const auto& action = log.transport_actions_[0];
        EXPECT_EQ(action.stream_id(), 0U);
        EXPECT_EQ(action.origin(), ruvia::http3_transport_action_origin::peer);
        EXPECT_EQ(action.action(), receive_reset ? ruvia::http3_transport_action::reset_stream : ruvia::http3_transport_action::stop_sending);
        EXPECT_EQ(static_cast<std::uint64_t>(action.error()), std::uint64_t{0x1f * 7 + 0x21});
        EXPECT_EQ(peers.server_.close_stream(0, reserved_error, reserved_error), ruvia::http3_transport_status::accepted);
        log.clear();
        while (auto event = peers.server_.next_event()) {
            log(*event);
        }
        ASSERT_EQ(log.closes_.size(), std::size_t{1});
        EXPECT_EQ(log.closes_[0].try_http3_error(), std::nullopt);
        EXPECT_EQ(log.closes_[0].error_code(), std::uint64_t{0x1f * 7 + 0x21});
        EXPECT_EQ(log.closes_[0].source(), ruvia::http_stream_close_source::peer);
    }
}

// RFC 9114 §5.2: request streams at or above the final GOAWAY identifier were
// not processed and may be retried; the client cancels what is still open and
// no later event names them.
TEST(Ruvia, http3_client_reports_requests_beyond_goaway_as_unprocessed) {
    http3_peers peers;
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_TRUE(client.ended(0));
    ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));

    // Streams 8 and up never reach the server before it drains.
    constexpr auto notice = (ruvia::http_stream_id{1} << 62) - 4;
    constexpr std::size_t queued_requests = 40;
    std::vector<ruvia::http_stream_id> queued_ids;
    std::string final_sequence = "G";
    for (std::size_t index = 0; index < queued_requests; ++index) {
        const auto stream_id = ruvia::http_stream_id{8} + 4 * static_cast<ruvia::http_stream_id>(index);
        ASSERT_EQ(peers.client_.submit_request_head(stream_id, get_request_head), ruvia::http_submit_status::accepted);
        queued_ids.push_back(stream_id);
        final_sequence.append("UTT");
    }
    ASSERT_EQ(peers.client_.submit_request_head(notice, get_request_head), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.server_.begin_drain(), ruvia::http_submit_status::accepted);
    client.clear();
    ASSERT_TRUE(peers.to_client(client));
    // Even the notice is an inclusive cutoff for the last possible request ID.
    EXPECT_EQ(client.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{std::nullopt}));
    EXPECT_EQ(client.unprocessed_, (std::vector<ruvia::http_stream_id>{notice}));
    EXPECT_EQ(client.sequence_, "GUTT");

    ASSERT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
    client.clear();
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.goaways_.size(), std::size_t{1});
    EXPECT_EQ(client.goaways_[0], std::optional<ruvia::http_stream_id>(8));
    EXPECT_EQ(client.unprocessed_, queued_ids);
    EXPECT_EQ(client.sequence_, final_sequence);
    for (const auto stream_id : queued_ids) {
        SCOPED_TRACE(stream_id);
        EXPECT_TRUE(has_local_cancel(client, stream_id, ruvia::http3_transport_action::stop_sending));
        EXPECT_TRUE(has_local_cancel(client, stream_id, ruvia::http3_transport_action::reset_stream));
    }

    // Stream 0 already completed; stream 4 is below the cutoff and completes now.
    ASSERT_TRUE(submit_no_content_response(peers.server_, 4).has_value());
    client.clear();
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.ended(4));
    EXPECT_TRUE(client.unprocessed_.empty());

    // QUIC retires the cancelled streams without another event naming them;
    // the two completed streams close cleanly without stream_closed events.
    EXPECT_EQ(peers.client_.close_stream(notice, std::nullopt, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
    for (const auto stream_id : queued_ids) {
        EXPECT_EQ(peers.client_.close_stream(stream_id, std::nullopt, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
    }
    EXPECT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    EXPECT_EQ(peers.client_.close_stream(4, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    client.clear();
    while (auto event = peers.client_.next_event()) {
        client(*event);
    }
    EXPECT_TRUE(client.closes_.empty());
    EXPECT_TRUE(peers.client_.drained());
}

TEST(Ruvia, http3_decreasing_peer_goaway_keeps_response_open_without_readmitting_requests) {
    http3_peers peers;
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    ASSERT_EQ(peers.client_.submit_request_head(4, get_request_head), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_request_head(8, get_request_head), ruvia::http_submit_status::accepted);

    ruvia::http_response response;
    response.body("hello");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    ASSERT_TRUE(peers.server_.submit_response_head(0, response, plan).has_value());
    ASSERT_EQ(peers.server_.submit_data(0, "he").consumed_bytes_, 2U);
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "HD");

    // Feed legal finite GOAWAYs on the established server control stream.
    // IDs 4 and 8 are in transit; only stream 0 has received a response.
    for (const auto cutoff : {16U, 8U, 4U}) {
        std::string payload;
        append_quic_varint(payload, cutoff);
        std::string frame;
        append_http3_wire_frame(frame, 0x7, payload);
        ASSERT_EQ(receive_http3_wire(peers.client_, 3, frame, false, peers.timestamp_, client).status_, ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(peers.client_.peer_draining());
        EXPECT_FALSE(peers.client_.local_draining());
        // Even below the first cutoff, stream 12 cannot open after GOAWAY.
        EXPECT_EQ(peers.client_.submit_request_head(12, get_request_head), ruvia::http_submit_status::closed);
    }
    EXPECT_EQ(client.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{16, 8, 4}));
    EXPECT_EQ(client.unprocessed_, (std::vector<ruvia::http_stream_id>{8, 4}));
    EXPECT_FALSE(client.ended(0));
    for (const auto id : {8U, 4U}) {
        EXPECT_TRUE(has_local_cancel(client, id, ruvia::http3_transport_action::stop_sending));
        EXPECT_TRUE(has_local_cancel(client, id, ruvia::http3_transport_action::reset_stream));
        ASSERT_EQ(peers.client_.close_stream(id, std::nullopt, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
    }

    ASSERT_EQ(peers.server_.submit_data(0, "llo").consumed_bytes_, 3U);
    ASSERT_EQ(peers.server_.finish_stream(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.data(0), "hello");
    ASSERT_EQ(client.ends_.size(), 1U);
    EXPECT_TRUE(client.ended(0));
    EXPECT_EQ(client.transport_actions_.size(), 4U);
    EXPECT_TRUE(client.closes_.empty());
    ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(peers.client_.drained());
    EXPECT_EQ(peers.client_.submit_request_head(12, get_request_head), ruvia::http_submit_status::closed);
}

TEST(Ruvia, http3_goaway_cancels_only_receive_half_after_request_fin) {
    http3_peers peers({.qpack_max_dtable_capacity_ = 0});
    http3_event_log server;
    http3_event_log client;
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(peers.client_.submit_request_head(0, get_request_head), ruvia::http_submit_status::accepted);
    // QUIC accepted the request with FIN, but the server has not processed it.
    ruvia::http3_stream_output output;
    ASSERT_EQ(peers.client_.peek_output(1024, output).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(output.stream_id_, 0U);
    ASSERT_TRUE(output.fin_);
    const auto bytes = output.byte_size();
    ASSERT_EQ(peers.client_.commit_output(0, bytes), ruvia::http3_transport_status::accepted);
    // Assume transport receipt without handing the request to this server's codec.
    ASSERT_EQ(peers.client_.acknowledge_output(0, bytes), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.unprocessed_, (std::vector<ruvia::http_stream_id>{0}));
    EXPECT_EQ(client.sequence_, "GUT");
    EXPECT_TRUE(has_local_cancel(client, 0, ruvia::http3_transport_action::stop_sending));
    EXPECT_EQ(peers.client_.close_stream(0, ruvia::http3_error_code::request_cancelled, std::nullopt), ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(peers.client_.next_event());
    EXPECT_TRUE(peers.client_.drained());
}

TEST(Ruvia, http3_rejection_after_informational_response_is_not_retryable) {
    http3_peers peers;
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
    ASSERT_EQ(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints)), ruvia::http_submit_status::accepted);
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.headers_.size(), 1U);
    ASSERT_TRUE(client.headers_.front().status_.has_value());
    ASSERT_EQ(client.headers_.front().status_->value(), 103U);

    ASSERT_EQ(peers.client_.shutdown_stream_read(0, ruvia::http3_error_code::request_rejected), ruvia::http3_transport_status::accepted);
    while (auto event = peers.client_.next_event()) {
        client(*event);
    }
    EXPECT_TRUE(client.unprocessed_.empty());
    ASSERT_EQ(client.transport_actions_.size(), 1U);
    EXPECT_EQ(client.transport_actions_.front().origin(), ruvia::http3_transport_action_origin::peer);
    EXPECT_EQ(client.transport_actions_.front().action(), ruvia::http3_transport_action::reset_stream);
    EXPECT_EQ(client.transport_actions_.front().error(), ruvia::http3_error_code::request_rejected);
    ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.ended(0));
}

// RFC 9114 §4.1.1: only a request without a response head can be reported
// as unprocessed.
TEST(Ruvia, http3_client_reports_rejected_requests_as_unprocessed_before_any_response_head) {
    for (const bool peer_reset : {true, false}) {
        SCOPED_TRACE(peer_reset);
        http3_peers peers;
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
        // RESET_STREAM ends the client's receive half, STOP_SENDING its send half.
        const auto terminate = [&](ruvia::http_stream_id stream_id) {
            return peer_reset ? peers.client_.shutdown_stream_read(stream_id, ruvia::http3_error_code::request_rejected) : peers.client_.shutdown_stream_write(stream_id, ruvia::http3_error_code::request_rejected);
        };
        ASSERT_EQ(terminate(0), ruvia::http3_transport_status::accepted);
        http3_event_log client;
        while (auto event = peers.client_.next_event()) {
            client(*event);
        }
        EXPECT_EQ(client.unprocessed_, (std::vector<ruvia::http_stream_id>{0}));
        EXPECT_EQ(client.sequence_, std::string("UT"));
        // The client cancels the half the server's frame left open.
        EXPECT_TRUE(has_local_cancel(client, 0, peer_reset ? ruvia::http3_transport_action::reset_stream : ruvia::http3_transport_action::stop_sending));
        EXPECT_EQ(peers.client_.close_stream(0, ruvia::http3_error_code::request_rejected, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
        EXPECT_FALSE(peers.client_.next_event().has_value());

        ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));
        ruvia::http_response head;
        ASSERT_TRUE(peers.server_.submit_streaming_response_head(4, std::move(head)).has_value());
        client.clear();
        ASSERT_TRUE(peers.to_client(client));
        ASSERT_EQ(client.headers_.size(), std::size_t{1});
        ASSERT_EQ(terminate(4), ruvia::http3_transport_status::accepted);
        client.clear();
        while (auto event = peers.client_.next_event()) {
            client(*event);
        }
        EXPECT_TRUE(client.unprocessed_.empty());
        ASSERT_EQ(client.transport_actions_.size(), std::size_t{1});
        EXPECT_EQ(client.transport_actions_[0].stream_id(), 4);
        EXPECT_EQ(client.transport_actions_[0].origin(), ruvia::http3_transport_action_origin::peer);
        EXPECT_EQ(client.transport_actions_[0].error(), ruvia::http3_error_code::request_rejected);
    }
}

// The observers see the received frame headers and QPACK field sections in
// wire order, before HTTP validation.
TEST(Ruvia, http3_frame_and_field_observers_report_received_wire_order) {
    http3_observation observation;
    http3_peers peers({.frame_observer_ = &http3_observation::frame, .field_observer_ = &http3_observation::field, .observer_context_ = &observation});
    ASSERT_EQ(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming()}), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_data(0, "abc").status_, ruvia::http_data_submit_status::complete);
    constexpr std::array trailers{ruvia::http_header_view{"x-checksum", "c2f1"}};
    ASSERT_EQ(peers.client_.finish_request(0, trailers), ruvia::http_finish_status::accepted);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_TRUE(server.ended(0));

    ASSERT_FALSE(observation.frames_.empty());
    for (std::size_t index = 0; index < observation.frames_.size(); ++index) {
        EXPECT_EQ(observation.frames_[index].observation_sequence_, index);
    }
    // The client control stream opens with SETTINGS (RFC 9114 §6.2.1).
    const auto control = std::ranges::find_if(observation.frames_, [](const auto& frame) {
        return frame.stream_id_ == 2;
    });
    ASSERT_NE(control, observation.frames_.end());
    EXPECT_EQ(control->type_, ruvia::http3_frame_type::settings);
    std::vector<ruvia::http3_frame_metadata> request;
    std::ranges::copy_if(observation.frames_, std::back_inserter(request), [](const auto& frame) {
        return frame.stream_id_ == 0;
    });
    ASSERT_EQ(request.size(), std::size_t{3});
    EXPECT_EQ(request[0].type_, ruvia::http3_frame_type::headers);
    EXPECT_EQ(request[1].type_, ruvia::http3_frame_type::data);
    EXPECT_EQ(request[1].payload_length_, std::uint64_t{3});
    EXPECT_EQ(request[2].type_, ruvia::http3_frame_type::headers);
    EXPECT_LT(request[0].observation_sequence_, request[1].observation_sequence_);
    EXPECT_LT(request[1].observation_sequence_, request[2].observation_sequence_);
    // QPACK encoder and decoder streams carry no frames.
    EXPECT_TRUE(std::ranges::none_of(observation.frames_, [](const auto& frame) {
        return frame.stream_id_ == 6 || frame.stream_id_ == 10;
    }));

    using phase = ruvia::http3_field_observation_phase;
    using section = ruvia::http3_field_section_kind;
    ASSERT_FALSE(observation.fields_.empty());
    const auto& begin = observation.fields_.front();
    EXPECT_EQ(begin.stream_id_, 0);
    EXPECT_EQ(begin.section_, section::header);
    EXPECT_EQ(begin.phase_, phase::begin);
    EXPECT_TRUE(begin.name_.empty() && begin.value_.empty());
    const auto header_end = std::ranges::find_if(observation.fields_, [](const auto& record) {
        return record.phase_ == phase::end;
    });
    ASSERT_NE(header_end, observation.fields_.end());
    EXPECT_EQ(header_end->section_, section::header);
    std::size_t header_fields = 0;
    bool saw_method = false;
    for (auto record = observation.fields_.begin() + 1; record != header_end; ++record) {
        EXPECT_EQ(record->phase_, phase::field);
        EXPECT_EQ(record->section_, section::header);
        EXPECT_EQ(record->field_index_, header_fields++);
        saw_method = saw_method || (record->name_ == ":method" && record->value_ == "POST");
    }
    EXPECT_TRUE(saw_method);
    EXPECT_EQ(header_end->field_index_, header_fields);
    ASSERT_EQ(observation.fields_.end() - header_end, 4);
    const auto trailer = header_end + 1;
    EXPECT_EQ(trailer[0].section_, section::trailer);
    EXPECT_EQ(trailer[0].phase_, phase::begin);
    EXPECT_EQ(trailer[1].section_, section::trailer);
    EXPECT_EQ(trailer[1].phase_, phase::field);
    EXPECT_EQ(trailer[1].name_, "x-checksum");
    EXPECT_EQ(trailer[1].value_, "c2f1");
    EXPECT_EQ(trailer[2].section_, section::trailer);
    EXPECT_EQ(trailer[2].phase_, phase::end);
    EXPECT_EQ(trailer[2].field_index_, std::size_t{1});
}

TEST(Ruvia, http3_settings_and_datagrams_are_negotiated_and_stream_scoped) {
    http3_peers peers({.enable_connect_protocol_ = true, .enable_h3_datagram_ = true}, {.enable_h3_datagram_ = true});
    EXPECT_TRUE(!peers.client_.peer_settings().has_value());
    http3_event_log log;
    EXPECT_TRUE(peers.to_client(log));
    EXPECT_TRUE(peers.to_server(log));
    const auto settings = peers.client_.peer_settings();
    EXPECT_TRUE(settings && settings->enable_connect_protocol_ && settings->h3_datagram_);
    EXPECT_TRUE(!peers.client_.datagram_prefix(0));
    EXPECT_TRUE(peers.send_request(0, get_request_head, false, log));
    const auto prefix = peers.client_.datagram_prefix(0);
    EXPECT_TRUE(prefix && prefix->size_ == 1 && prefix->bytes_[0] == std::byte{0});
    const std::string wire("\0\0echo", 6);
    EXPECT_TRUE(peers.server_.read_datagram(ruvia::as_bytes(wire)).status_ == ruvia::http3_transport_status::accepted);
    // Public input calls must drain the prior event before appending more.
    EXPECT_TRUE(peers.server_.read_datagram(ruvia::as_bytes(wire)).status_ == ruvia::http3_transport_status::events_pending);
    auto event = peers.server_.next_event();
    auto* datagram = event ? event->datagram() : nullptr;
    ASSERT_NE(datagram, nullptr);
    EXPECT_EQ(datagram->stream_id(), 0U);
    EXPECT_EQ(datagram->bytes().data(), ruvia::as_bytes(wire).data() + 1);
    EXPECT_EQ(std::move(*datagram).take_text(), std::string_view("\0echo", 5));
    EXPECT_TRUE(datagram->bytes().empty());
    EXPECT_TRUE(!peers.server_.next_event());
    // An unknown request stream is dropped, not retained for future streams.
    const std::string unknown("\1\0echo", 6);
    EXPECT_TRUE(peers.server_.read_datagram(ruvia::as_bytes(unknown)).status_ == ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(!peers.server_.next_event());
    EXPECT_TRUE(peers.server_.close_stream(0, ruvia::http3_error_code::request_cancelled, ruvia::http3_error_code::request_cancelled) == ruvia::http3_transport_status::accepted);
    while (peers.server_.next_event()) {
    }
    EXPECT_TRUE(!peers.server_.datagram_prefix(0));
    EXPECT_TRUE(peers.server_.read_datagram(ruvia::as_bytes(wire)).status_ == ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(!peers.server_.next_event());
}

TEST(Ruvia, http3_owned_datagrams_survive_input_reuse_and_transfer_binary_payloads) {
    http3_peers peers({.enable_h3_datagram_ = true, .own_data_events_ = true}, {.enable_h3_datagram_ = true});
    http3_event_log log;
    ASSERT_TRUE(peers.send_request(0, get_request_head, false, log));
    for (const auto size : {0U, 8U, 1024U}) {
        SCOPED_TRACE(size);
        std::string payload(size, '\xff');
        if (!payload.empty()) {
            payload.front() = '\0';
        }
        auto wire = std::string(1, '\0') + payload;
        ASSERT_EQ(peers.server_.read_datagram(ruvia::as_bytes(wire)).status_, ruvia::http3_transport_status::accepted);
        std::ranges::fill(wire, '\0');
        auto first = peers.server_.next_event();
        ASSERT_TRUE(first && first->datagram());
        ASSERT_EQ(peers.server_.read_datagram(ruvia::as_bytes(wire)).status_, ruvia::http3_transport_status::accepted);
        auto second = peers.server_.next_event();
        ASSERT_TRUE(second && second->datagram());
        const auto bytes = ruvia::as_bytes(payload);
        EXPECT_EQ(std::move(*first->datagram()).take_bytes(), std::vector<std::byte>(bytes.begin(), bytes.end()));
        EXPECT_TRUE(first->datagram()->bytes().empty());
        EXPECT_EQ(std::move(*second->datagram()).take_text(), std::string(size, '\0'));
        EXPECT_TRUE(second->datagram()->text().empty());
    }
}

TEST(Ruvia, http3_datagram_truncated_prefix_and_disabled_setting_are_connection_errors) {
    auto enabled = ruvia::http3_connection::server({.enable_h3_datagram_ = true});
    const auto truncated = enabled.read_datagram(ruvia::as_bytes("\x40"));
    EXPECT_TRUE(truncated.status_ == ruvia::http3_transport_status::protocol_error);
    EXPECT_EQ(truncated.error_code_, std::optional(ruvia::http3_error_code::datagram_error));
    auto disabled = ruvia::http3_connection::server();
    const std::string wire("\0hello", 6);
    EXPECT_TRUE(disabled.read_datagram(ruvia::as_bytes(wire)).status_ == ruvia::http3_transport_status::protocol_error);
}

TEST(Ruvia, http3_control_bind_rejects_wrong_stream_classes_without_consuming_the_binding) {
    auto client = ruvia::http3_connection::client({});
    EXPECT_EQ(client.bind_control_streams(0, 6, 10), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(client.bind_control_streams(2, 7, 10), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(client.bind_control_streams(2, 6, 11), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(client.bind_control_streams(2, 6, 10), ruvia::http3_transport_status::accepted);
}

TEST(Ruvia, http3_rejects_settings_that_do_not_fit_a_wire_integer) {
    constexpr auto too_large = std::uint64_t{1} << 62;
    EXPECT_THROW((void)ruvia::http3_connection::server({.max_field_section_size_ = too_large}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http3_connection::server({.qpack_max_dtable_capacity_ = too_large}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http3_connection::server({.qpack_blocked_streams_ = too_large}), std::invalid_argument);
}

TEST(Ruvia, http3_origin_frame_advertises_initial_and_dynamic_origins) {
    constexpr std::array<std::string_view, 2> initial_origins{
        "https://example.test",
        "https://api.example.test:8443",
    };
    http3_peers peers({.origins_ = initial_origins});

    http3_event_log client_log;
    EXPECT_TRUE(peers.to_client(client_log));
    EXPECT_EQ(client_log.origins_.size(), std::size_t{1});
    if (client_log.origins_.size() == 1) {
        EXPECT_EQ(client_log.origins_[0].size(), std::size_t{2});
        if (client_log.origins_[0].size() == 2) {
            EXPECT_EQ(client_log.origins_[0][0], std::string("https://example.test"));
            EXPECT_EQ(client_log.origins_[0][1], std::string("https://api.example.test:8443"));
        }
    }

    constexpr std::array<std::string_view, 1> dynamic_origins{"https://cdn.example.test"};
    EXPECT_TRUE(peers.client_.submit_origin_advertisement(dynamic_origins) == ruvia::http_submit_status::invalid_state);
    EXPECT_TRUE(peers.server_.submit_origin_advertisement(dynamic_origins) == ruvia::http_submit_status::accepted);
    EXPECT_TRUE(peers.server_.submit_origin_advertisement(std::span<const std::string_view>{}) == ruvia::http_submit_status::accepted);
    constexpr std::array<std::string_view, 1> invalid_origin{"not-an-origin"};
    EXPECT_THROW((void)ruvia::http3_connection::server({.origins_ = invalid_origin}), std::invalid_argument);
    EXPECT_TRUE(peers.server_.submit_origin_advertisement(invalid_origin) == ruvia::http_submit_status::invalid_message);

    client_log.clear();
    EXPECT_TRUE(peers.to_client(client_log));
    EXPECT_EQ(client_log.origins_.size(), std::size_t{2});
    if (client_log.origins_.size() == 2) {
        EXPECT_EQ(client_log.origins_[0].size(), std::size_t{1});
        if (!client_log.origins_[0].empty()) {
            EXPECT_EQ(client_log.origins_[0][0], std::string("https://cdn.example.test"));
        }
        EXPECT_TRUE(client_log.origins_[1].empty());
    }
}

TEST(Ruvia, http3_fragmented_origin_frames_share_control_ack_budget) {
    constexpr std::array<std::string_view, 1> initial_origins{"https://initial.example.test"};
    constexpr std::array<std::string_view, 3> dynamic_origins{"https://example.test", "https://api.example.test:8443", "https://cdn.example.test"};
    constexpr auto payload_size = 2 * dynamic_origins.size() + dynamic_origins[0].size() + dynamic_origins[1].size() + dynamic_origins[2].size();
    // One type byte and a two-byte length for the list, then a two-byte empty frame.
    constexpr auto output_budget = 3 + payload_size + 2;
    constexpr ruvia::http_stream_id server_control_stream = 3;
    http3_peers peers({.max_stream_output_bytes_ = output_budget, .origins_ = initial_origins});
    ASSERT_EQ(peers.server_.submit_origin_advertisement(dynamic_origins), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);

    http3_event_log client_log;
    std::vector<http3_withheld_acknowledgement> withheld;
    ASSERT_TRUE(relay_http3(peers.server_, peers.client_, client_log, peers.timestamp_, &withheld, 1));
    ASSERT_TRUE(peers.client_.peer_settings().has_value());
    const std::vector<std::string> initial(initial_origins.begin(), initial_origins.end());
    const std::vector<std::string> dynamic(dynamic_origins.begin(), dynamic_origins.end());
    EXPECT_EQ(client_log.origins_, (std::vector<std::vector<std::string>>{initial, dynamic, {}}));
    EXPECT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::backpressured);

    std::size_t control_bytes = 0;
    for (const auto& acknowledgement : withheld) {
        if (acknowledgement.stream_id_ == server_control_stream) {
            control_bytes += acknowledgement.bytes_;
        } else {
            ASSERT_EQ(peers.server_.acknowledge_output(acknowledgement.stream_id_, acknowledgement.bytes_), ruvia::http3_transport_status::accepted);
        }
    }
    // This wire ACK spans both nghttp3's control bytes and the first byte
    // of the dynamic ORIGIN. It cannot free enough space for an empty frame.
    ASSERT_GT(control_bytes, output_budget);
    ASSERT_EQ(peers.server_.acknowledge_output(server_control_stream, control_bytes - output_budget + 1), ruvia::http3_transport_status::accepted);
    EXPECT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::backpressured);
    ASSERT_EQ(peers.server_.acknowledge_output(server_control_stream, output_budget - 1), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.submit_origin_advertisement(dynamic_origins), ruvia::http_submit_status::accepted);
    client_log.clear();
    ASSERT_TRUE(peers.to_client(client_log));
    EXPECT_EQ(client_log.origins_, (std::vector<std::vector<std::string>>{dynamic}));
}

TEST(Ruvia, http3_origin_offer_survives_appends_and_ack_of_earlier_control_bytes) {
    http3_peers peers;
    http3_event_log client;
    std::vector<http3_withheld_acknowledgement> withheld;
    ASSERT_TRUE(peers.to_client(client, &withheld));

    constexpr ruvia::http_stream_id control = 3;
    auto& server = peers.server_;
    ASSERT_EQ(server.submit_origin_advertisement({"https://a.test"}), ruvia::http_submit_status::accepted);
    ruvia::http3_stream_output offer;
    ASSERT_EQ(server.peek_output(1024, offer).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(offer.stream_id_, control);
    EXPECT_FALSE(server.output_flushed(control));
    ASSERT_TRUE(acknowledge_http3(server, withheld));

    // These frames must not extend the offer, even before its first commit.
    ASSERT_EQ(server.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);
    ASSERT_EQ(server.submit_origin_advertisement({"https://second.example.test", "https://third.example.test"}), ruvia::http_submit_status::accepted);
    const auto bytes = offer.byte_size();
    ASSERT_EQ(server.commit_output(control, bytes), ruvia::http3_transport_status::accepted);
    for (std::size_t i = 0; i < offer.buffer_count_; ++i) {
        ASSERT_EQ(receive_http3_wire(peers.client_, control, ruvia::as_chars(offer.buffers_[i]), false, peers.timestamp_, client).status_, ruvia::http3_transport_status::accepted);
    }
    ASSERT_EQ(server.acknowledge_output(control, bytes), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(relay_http3(server, peers.client_, client, peers.timestamp_, nullptr, 7));
    EXPECT_EQ(client.origins_, (std::vector<std::vector<std::string>>{{"https://a.test"}, {}, {"https://second.example.test", "https://third.example.test"}}));
    EXPECT_TRUE(server.output_flushed(control));
}

TEST(Ruvia, http3_origin_ack_skips_a_goaway_between_advertisements) {
    constexpr ruvia::http_stream_id control = 3;
    http3_peers peers({.max_stream_output_bytes_ = 3});
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));

    // ACK the type byte before the rest of this empty ORIGIN is even written.
    ASSERT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);
    ruvia::http3_stream_output output;
    ASSERT_EQ(peers.server_.peek_output(1, output).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(output.stream_id_, control);
    ASSERT_EQ(peers.server_.commit_output(control, 1), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.client_.read_stream(control, output.buffers_[0], ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.acknowledge_output(control, 1), ruvia::http3_transport_status::accepted);

    std::vector<http3_withheld_acknowledgement> withheld;
    ASSERT_TRUE(peers.to_client(client, &withheld));
    ASSERT_EQ(peers.server_.begin_drain(), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_client(client, &withheld));
    ASSERT_EQ(client.origins_.size(), 2U);
    ASSERT_EQ(client.goaways_.size(), 1U);

    std::size_t bytes = 0;
    for (const auto& ack : withheld) {
        ASSERT_EQ(ack.stream_id_, control);
        bytes += ack.bytes_;
    }
    // Through GOAWAY there is only one free byte. The next ORIGIN byte
    // releases just enough budget for another two-byte frame.
    ASSERT_GT(bytes, 3U);
    ASSERT_EQ(peers.server_.acknowledge_output(control, bytes - 2), ruvia::http3_transport_status::accepted);
    EXPECT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::backpressured);
    ASSERT_EQ(peers.server_.acknowledge_output(control, 1), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.server_.acknowledge_output(control, 1), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.origins_.size(), 3U);
}

TEST(Ruvia, http3_origin_drain_waits_for_queued_control_output) {
    http3_peers peers;
    http3_event_log client_log;
    http3_event_log server_log;
    ASSERT_TRUE(peers.to_client(client_log));
    ASSERT_TRUE(peers.to_server(server_log));

    ASSERT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);
    constexpr ruvia::http_stream_id server_control_stream = 3;
    EXPECT_FALSE(peers.server_.output_flushed(server_control_stream));
    ruvia::http3_stream_output first;
    ASSERT_EQ(peers.server_.peek_output(1, first).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(first.stream_id_, server_control_stream);
    ASSERT_EQ(first.byte_size(), 1U);
    EXPECT_EQ(peers.server_.commit_output(server_control_stream, 2), ruvia::http3_transport_status::invalid_state);
    ASSERT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
    std::size_t committed_bytes = 0;
    for (; committed_bytes < 64; ++committed_bytes) {
        ruvia::http3_stream_output output;
        const auto offered = peers.server_.peek_output(64, output);
        if (offered.status_ == ruvia::http3_transport_status::would_block) {
            break;
        }
        ASSERT_EQ(offered.status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(output.stream_id_, server_control_stream);
        ASSERT_FALSE(output.buffers_[0].empty());
        // QUIC accepts just the first byte of the offer, without an ACK yet.
        ASSERT_EQ(peers.server_.commit_output(server_control_stream, 1), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.client_.read_stream(server_control_stream, output.buffers_[0].first(1), ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
        while (auto event = peers.client_.next_event()) {
            client_log(*event);
        }
        if (client_log.origins_.empty() || client_log.goaways_.empty()) {
            EXPECT_FALSE(peers.server_.drained());
        }
    }
    ASSERT_EQ(client_log.goaways_.size(), 1);
    ASSERT_EQ(client_log.origins_.size(), 1);
    EXPECT_TRUE(client_log.origins_.front().empty());
    EXPECT_TRUE(peers.server_.output_flushed(server_control_stream));
    EXPECT_TRUE(peers.server_.drained());
    ASSERT_EQ(peers.server_.acknowledge_output(server_control_stream, committed_bytes), ruvia::http3_transport_status::accepted);
}

TEST(Ruvia, http3_push_credit_preserves_following_request_priority_update) {
    http3_peers peers;
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    server.clear();

    // Credit starts at zero and increases across the QUIC varint boundary.
    // The server need not use the credit to accept it (RFC 9114 §7.2.7).
    std::string control;
    append_http3_wire_frame(control, 0x0d, std::string_view("\0", 1));
    std::string credit;
    append_quic_varint(credit, 64);
    append_http3_wire_frame(control, 0x0d, credit);
    const auto split = control.size() - 1;
    std::string priority;
    append_quic_varint(priority, 0);
    priority.append("u=1, i");
    append_http3_wire_frame(control, 0xf0700, priority);
    const std::string_view wire(control);
    ASSERT_EQ(receive_http3_wire(peers.server_, 2, wire.substr(0, split), false, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(receive_http3_wire(peers.server_, 2, wire.substr(split), false, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(server.sequence_.empty());
    const auto updated = peers.server_.stream_priority(0);
    ASSERT_TRUE(updated);
    EXPECT_EQ(updated->urgency_.value(), 1);
    EXPECT_TRUE(updated->incremental_);

    ASSERT_TRUE(peers.send_request(4, {.authority_ = "example.test", .target_ = "/next"}, true, server));
    ASSERT_EQ(server.headers_.size(), 1U);
    EXPECT_EQ(server.headers_[0].stream_id_, 4U);
    EXPECT_EQ(server.headers_[0].field(":path"), "/next");
    EXPECT_TRUE(server.ended(4));
    ASSERT_TRUE(submit_no_content_response(peers.server_, 4).has_value());
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.ended(4));
}

TEST(Ruvia, http3_priority_headers_and_priority_update_frames_reprioritize_streams) {
    http3_peers peers;
    http3_event_log client_log;
    http3_event_log server_log;
    EXPECT_TRUE(peers.to_client(client_log));
    EXPECT_TRUE(peers.to_server(server_log));

    constexpr std::array priority_fields{ruvia::http_header_view{"priority", "u=1"}};
    const ruvia::http_request_head_view prioritized_request_head{.authority_ = "example.test", .target_ = "/resource", .headers_ = priority_fields};
    EXPECT_TRUE(peers.send_request(0, prioritized_request_head, true, server_log));
    const auto initial_priority = peers.server_.stream_priority(0);
    ASSERT_TRUE(initial_priority);
    EXPECT_EQ(initial_priority->urgency_.value(), 1);
    EXPECT_FALSE(initial_priority->incremental_);

    ASSERT_TRUE(peers.send_request(4, get_request_head, true, server_log));
    const auto default_priority = peers.server_.stream_priority(4);
    ASSERT_TRUE(default_priority);
    EXPECT_EQ(default_priority->urgency_.value(), 3);
    EXPECT_FALSE(default_priority->incremental_);

    ASSERT_EQ(peers.client_.submit_priority_update(0, {.urgency_ = 5, .incremental_ = true}), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_server(server_log));
    const auto updated_priority = peers.server_.stream_priority(0);
    ASSERT_TRUE(updated_priority);
    EXPECT_EQ(updated_priority->urgency_.value(), 5);
    EXPECT_TRUE(updated_priority->incremental_);

    ruvia::http_response response;
    response.header("Priority", "u=2");
    response.body("prioritized");
    EXPECT_TRUE(peers.server_.submit_response_head(0, response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response)).has_value());
    // A response header overrides only its own members, unlike PRIORITY_UPDATE.
    const auto overridden = peers.server_.stream_priority(0);
    ASSERT_TRUE(overridden);
    EXPECT_EQ(overridden->urgency_.value(), 2);
    EXPECT_TRUE(overridden->incremental_);
    EXPECT_EQ(peers.server_.submit_data(0, response.body()).consumed_bytes_, response.body().size());
    EXPECT_TRUE(peers.server_.finish_stream(0) == ruvia::http_finish_status::accepted);
    EXPECT_TRUE(peers.to_client(client_log));
    ASSERT_EQ(client_log.headers_.size(), std::size_t{1});
    EXPECT_EQ(client_log.headers_[0].field("priority"), "u=2");

    ASSERT_EQ(peers.client_.submit_priority_update(4, {.urgency_ = 6, .incremental_ = true}), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_server(server_log));
    ruvia::http_response second_response;
    second_response.header("Priority", "u=9, i=?0");
    ASSERT_TRUE(peers.server_.submit_response_head(4, second_response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, second_response)).has_value());
    const auto second_priority = peers.server_.stream_priority(4);
    ASSERT_TRUE(second_priority);
    EXPECT_EQ(second_priority->urgency_.value(), 6);
    EXPECT_FALSE(second_priority->incremental_);
}

TEST(Ruvia, http3_priority_updates_reset_defaults_across_stream_id_varint_boundary) {
    http3_peers peers;
    http3_event_log client_log;
    http3_event_log server_log;
    ASSERT_TRUE(peers.to_client(client_log));
    ASSERT_TRUE(peers.to_server(server_log));

    constexpr std::array headers{
        ruvia::http_header_view{"priority", R"(u=7;marker, i, extension=(3.14;a "x\\y" :YWJj:);*flag)"},
    };
    const ruvia::http_request_head_view request{.authority_ = "example.test", .target_ = "/resource", .headers_ = headers};
    // Client-initiated bidirectional stream IDs increment by four. Open them
    // in order through the last one-byte ID (60) and the first two-byte ID (64).
    for (std::uint64_t id = 0; id <= 64; id += 4) {
        ASSERT_TRUE(peers.send_request(id, request, true, server_log));
    }
    const auto check_priority = [&](ruvia::http_stream_id id, std::uint8_t urgency, bool incremental) {
        SCOPED_TRACE(id);
        const auto actual = peers.server_.stream_priority(id);
        ASSERT_TRUE(actual.has_value());
        EXPECT_EQ(actual->urgency_.value(), urgency);
        EXPECT_EQ(actual->incremental_, incremental);
    };
    const auto update_priority = [&](ruvia::http_stream_id id, ruvia::http_priority_fields fields) {
        ASSERT_TRUE(peers.client_.submit_priority_update(id, fields) == ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_server(server_log));
    };
    check_priority(60, 7, true);
    check_priority(64, 7, true);
    ASSERT_NO_FATAL_FAILURE(update_priority(60, {.incremental_ = true}));
    check_priority(60, 3, true);
    check_priority(64, 7, true);
    ASSERT_NO_FATAL_FAILURE(update_priority(64, {.urgency_ = 0}));
    check_priority(60, 3, true);
    check_priority(64, 0, false);
    ASSERT_NO_FATAL_FAILURE(update_priority(64, {}));
    check_priority(60, 3, true);
    check_priority(64, 3, false);
}

TEST(Ruvia, http3_latest_priority_update_beats_a_later_arriving_request_header) {
    http3_peers peers;
    http3_event_log client_log;
    http3_event_log server_log;
    ASSERT_TRUE(peers.to_client(client_log));
    ASSERT_TRUE(peers.to_server(server_log));

    constexpr std::array fields{ruvia::http_header_view{"priority", "u=7"}};
    const ruvia::http_request_head_view request{.authority_ = "example.test", .target_ = "/resource", .headers_ = fields};
    ASSERT_EQ(peers.client_.submit_request_head(0, request), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.block_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.client_.submit_priority_update(0, {.urgency_ = 1}), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_priority_update(0, {.incremental_ = true}), ruvia::http_submit_status::accepted);
    // Control-stream frames can arrive before any bytes on the request stream.
    ASSERT_TRUE(relay_http3(peers.client_, peers.server_, server_log, peers.timestamp_, nullptr, 1));
    ASSERT_TRUE(server_log.headers_.empty());

    ASSERT_EQ(peers.client_.unblock_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_server(server_log));
    ASSERT_EQ(server_log.headers_.size(), 1U);
    EXPECT_EQ(server_log.headers_[0].field("priority"), "u=7");
    const auto priority = peers.server_.stream_priority(0);
    ASSERT_TRUE(priority);
    EXPECT_EQ(priority->urgency_.value(), 3);
    EXPECT_TRUE(priority->incremental_);
}

TEST(Ruvia, http3_priority_updates_reschedule_queued_response_data) {
    struct scheduling_case final {
        ruvia::http_priority_fields update_;
        ruvia::http_priority effective_;
        ruvia::http_stream_id first_stream_;
        bool interleaved_;
    };
    const scheduling_case cases[]{
        {{}, {3, false}, 4, false},
        {{.urgency_ = 2}, {2, false}, 0, false},
        {{.urgency_ = 2, .incremental_ = true}, {2, true}, 0, true},
    };
    const std::string first_body(4096, 'a');
    const std::string second_body(4096, 'b');
    for (const auto& test : cases) {
        SCOPED_TRACE(ruvia::format_http_priority(test.update_));
        http3_peers peers;
        http3_event_log client_log;
        http3_event_log server_log;
        ASSERT_TRUE(peers.to_client(client_log));
        ASSERT_TRUE(peers.to_server(server_log));

        constexpr std::array first_fields{ruvia::http_header_view{"priority", "u=0, i"}};
        constexpr std::array second_fields{ruvia::http_header_view{"priority", "u=2, i"}};
        ASSERT_TRUE(peers.send_request(0, {.authority_ = "example.test", .target_ = "/first", .headers_ = first_fields}, true, server_log));
        ASSERT_TRUE(peers.send_request(4, {.authority_ = "example.test", .target_ = "/second", .headers_ = second_fields}, true, server_log));
        for (const auto& [id, body] : {std::pair{0, std::string_view(first_body)}, std::pair{4, std::string_view(second_body)}}) {
            ruvia::http_response response;
            response.body(body);
            ASSERT_TRUE(peers.server_.submit_response_head(id, response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response)).has_value());
            ASSERT_EQ(peers.server_.submit_data(id, response.body()).consumed_bytes_, body.size());
            ASSERT_EQ(peers.server_.finish_stream(id), ruvia::http_finish_status::accepted);
        }

        ASSERT_EQ(peers.client_.submit_priority_update(0, test.update_), ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_server(server_log));
        const auto updated = peers.server_.stream_priority(0);
        ASSERT_TRUE(updated);
        EXPECT_EQ(updated->urgency_, test.effective_.urgency_);
        EXPECT_EQ(updated->incremental_, test.effective_.incremental_);
        const auto untouched = peers.server_.stream_priority(4);
        ASSERT_TRUE(untouched);
        EXPECT_EQ(untouched->urgency_.value(), 2);
        EXPECT_TRUE(untouched->incremental_);

        bool interleaved = false;
        const auto consume = [&](const ruvia::http3_event& event) {
            if (const auto* data = event.data(); data && data->stream_id() != test.first_stream_ && !client_log.ended(test.first_stream_)) {
                interleaved = true;
            }
            client_log(event);
        };
        ASSERT_TRUE(relay_http3(peers.server_, peers.client_, consume, peers.timestamp_, nullptr, 1024));
        ASSERT_FALSE(client_log.body_.empty());
        EXPECT_EQ(client_log.body_.front().first, test.first_stream_);
        EXPECT_EQ(interleaved, test.interleaved_);
        EXPECT_EQ(client_log.data(0), first_body);
        EXPECT_EQ(client_log.data(4), second_body);
        EXPECT_TRUE(client_log.ended(0));
        EXPECT_TRUE(client_log.ended(4));
    }
}

TEST(Ruvia, http3_request_enforces_declared_content_length) {
    http3_peers peers;
    http3_event_log client_log;
    http3_event_log server_log;
    EXPECT_TRUE(peers.to_client(client_log));
    EXPECT_TRUE(peers.to_server(server_log));

    constexpr std::array fields{ruvia::http_header_view{"Content-Type", "application/octet-stream"}};
    EXPECT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .headers_ = fields, .content_ = ruvia::http_request_content_plan::streaming(5)}) == ruvia::http_submit_status::accepted);
    EXPECT_TRUE(peers.client_.submit_data(0, "abc").status_ == ruvia::http_data_submit_status::complete);
    // Content short of or beyond the declared length is a value failure
    // that leaves the stream open.
    EXPECT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::invalid_message);
    const auto overrun = peers.client_.submit_data(0, "def");
    EXPECT_EQ(overrun.status_, ruvia::http_data_submit_status::invalid_message);
    EXPECT_EQ(overrun.consumed_bytes_, std::size_t{0});
    EXPECT_TRUE(peers.client_.submit_data(0, "de").status_ == ruvia::http_data_submit_status::complete);
    EXPECT_TRUE(peers.client_.finish_stream(0) == ruvia::http_finish_status::accepted);
    EXPECT_TRUE(peers.to_server(server_log));
    EXPECT_EQ(server_log.data(0), "abcde");
    EXPECT_TRUE(server_log.ended(0));
    // Finished content is a caller ordering error, not a value.
    EXPECT_THROW((void)peers.client_.finish_stream(0), std::logic_error);
    EXPECT_THROW((void)peers.client_.submit_data(0, "f"), std::logic_error);
}

TEST(Ruvia, http3_concurrent_streams_interleave_partial_header_blocks) {
    http3_peers peers;
    http3_event_log client_log;
    http3_event_log server_log;
    EXPECT_TRUE(peers.to_client(client_log));
    EXPECT_TRUE(peers.to_server(server_log));

    EXPECT_TRUE(peers.client_.submit_request_head(0, get_request_head) == ruvia::http_submit_status::accepted);
    EXPECT_TRUE(peers.client_.submit_request_head(4, get_request_head) == ruvia::http_submit_status::accepted);

    std::vector<std::byte> stream0;
    std::vector<std::byte> stream4;
    ruvia::http3_stream_output out;
    while (peers.client_.peek_output(64 * 1024, out).status_ == ruvia::http3_transport_status::accepted) {
        const auto size = out.byte_size();
        if (out.stream_id_ == 0 || out.stream_id_ == 4) {
            auto& dst = out.stream_id_ == 0 ? stream0 : stream4;
            for (std::size_t idx = 0; idx < out.buffer_count_; ++idx) {
                dst.insert(dst.end(), out.buffers_[idx].begin(), out.buffers_[idx].end());
            }
        } else {
            for (std::size_t idx = 0; idx < out.buffer_count_; ++idx) {
                EXPECT_TRUE(peers.server_.read_stream(out.stream_id_, out.buffers_[idx], out.fin_ ? ruvia::http_stream_end::end_stream : ruvia::http_stream_end::keep_open, 1).status_ == ruvia::http3_transport_status::accepted);
            }
        }
        EXPECT_TRUE(peers.client_.commit_output(out.stream_id_, size) == ruvia::http3_transport_status::accepted);
        if (size != 0) {
            EXPECT_TRUE(peers.client_.acknowledge_output(out.stream_id_, size) == ruvia::http3_transport_status::accepted);
        }
    }
    EXPECT_TRUE(stream0.size() > std::size_t{4});
    EXPECT_TRUE(stream4.size() > std::size_t{4});

    // Feed the first half of stream 0's HEADERS frame, then all of stream 4's
    // HEADERS frame, then the rest of stream 0's HEADERS frame.
    const auto split = stream0.size() / 2;
    EXPECT_TRUE(peers.server_.read_stream(0, std::span(stream0.data(), split), ruvia::http_stream_end::keep_open, 1).status_ == ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(peers.server_.header_block_in_progress());
    EXPECT_TRUE(peers.server_.read_stream(4, stream4, ruvia::http_stream_end::end_stream, 2).status_ == ruvia::http3_transport_status::accepted);
    while (auto ev = peers.server_.next_event()) {
        server_log(*ev);
    }
    EXPECT_TRUE(peers.server_.header_block_in_progress());
    EXPECT_TRUE(peers.server_.read_stream(0, std::span(stream0.data() + split, stream0.size() - split), ruvia::http_stream_end::end_stream, 3).status_ == ruvia::http3_transport_status::accepted);
    while (auto ev = peers.server_.next_event()) {
        server_log(*ev);
    }
    EXPECT_TRUE(!peers.server_.header_block_in_progress());
    EXPECT_EQ(server_log.headers_.size(), std::size_t{2});
}
