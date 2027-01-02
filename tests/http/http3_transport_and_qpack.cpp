#if defined(RUVIA_ENABLE_HTTP3)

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
#include "ruvia/http_cache.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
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
constexpr bool can_read_http3_stream = requires(ruvia::http3_connection& c, bytes_type&& b) { c.read_stream(0, std::forward<bytes_type>(b), ruvia::http_stream_end::keep_open, 0); };
template <typename bytes_type>
constexpr bool can_read_http3_datagram = requires(ruvia::http3_connection& c, bytes_type&& b) { c.read_datagram(std::forward<bytes_type>(b)); };

// Received DATA credit is linear.
static_assert(!std::is_copy_constructible_v<ruvia::http_received_data_credit> && !std::is_copy_assignable_v<ruvia::http_received_data_credit>);
static_assert(!std::is_move_assignable_v<ruvia::http_received_data_credit> && std::is_nothrow_move_constructible_v<ruvia::http_received_data_credit> && !std::is_default_constructible_v<ruvia::http_received_data_credit>);

static_assert(can_read_http3_stream<std::vector<std::byte>&> && can_read_http3_stream<const std::vector<std::byte>&> && can_read_http3_stream<std::byte (&)[3]> && can_read_http3_stream<std::span<const std::byte>> && can_read_http3_stream<ruvia::borrowed_span<std::byte>>);
static_assert(!can_read_http3_stream<std::vector<std::byte>> && !can_read_http3_stream<const std::vector<std::byte>> && !can_read_http3_stream<std::initializer_list<std::byte>> && !can_read_http3_stream<std::initializer_list<std::byte>&>);
static_assert(![]<typename T = ruvia::http3_connection> {
    return requires(T& c) { c.read_stream(0, {std::byte{1}, std::byte{2}}, ruvia::http_stream_end::keep_open, 0); };
}());

static_assert(can_read_http3_datagram<std::vector<std::byte>&> && can_read_http3_datagram<const std::vector<std::byte>&> && can_read_http3_datagram<std::byte (&)[3]> && can_read_http3_datagram<std::span<const std::byte>> && can_read_http3_datagram<ruvia::borrowed_span<std::byte>>);
static_assert(!can_read_http3_datagram<std::vector<std::byte>> && !can_read_http3_datagram<const std::vector<std::byte>> && !can_read_http3_datagram<std::initializer_list<std::byte>> && !can_read_http3_datagram<std::initializer_list<std::byte>&>);
static_assert([]<typename T = ruvia::http3_connection&> {
    return requires(T&& c, ruvia::byte_view b) { std::forward<T>(c).read_datagram(b); };
}());
static_assert(![]<typename T = ruvia::http3_connection> {
    return requires(T&& c, ruvia::byte_view b) { std::forward<T>(c).read_datagram(b); };
}());
static_assert(![]<typename T = ruvia::http3_connection> {
    return requires(T& c) { c.read_datagram({std::byte{1}, std::byte{2}}); };
}());

constexpr auto reserved_error = static_cast<ruvia::http3_error_code>(0x1f * 7 + 0x21);

[[nodiscard]] bool submit_post(http3_peers& peers, ruvia::http_stream_id stream_id, std::string_view content) {
    return peers.client_.submit_request_head(stream_id, {.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::known_length(content.size())}) == ruvia::http_submit_status::accepted && peers.client_.submit_data(stream_id, content).consumed_bytes_ == content.size() && peers.client_.finish_stream(stream_id) == ruvia::http_finish_status::accepted;
}

}  // namespace

TEST(Ruvia, http3_transport_offsets_reject_unaccepted_bytes_without_losing_output) {
    http3_peers peers({.settings_ = {.qpack_max_dtable_capacity_ = 0}});
    ASSERT_TRUE(peers.exchange_settings());
    ASSERT_EQ(peers.client_.submit_request_head(0, get_request_head), ruvia::http_submit_status::accepted);
    ruvia::http3_stream_output out;
    ASSERT_EQ(peers.client_.peek_output(1, out).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(out.stream_id_, 0U);
    ASSERT_EQ(out.byte_size(), 1U);
    ASSERT_FALSE(out.fin_);
    EXPECT_EQ(peers.client_.commit_output(4, 1), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(peers.client_.commit_output(0, 2), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(peers.client_.acknowledge_output(0, 1), ruvia::http3_transport_status::invalid_state);

    const auto b0 = out.buffers_.front();
    ASSERT_EQ(peers.client_.commit_output(0, 1), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.read_stream(0, b0, ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
    EXPECT_EQ(peers.client_.commit_output(0, 1), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(peers.client_.acknowledge_output(0, 2), ruvia::http3_transport_status::invalid_state);
    ASSERT_EQ(peers.client_.acknowledge_output(0, 1), ruvia::http3_transport_status::accepted);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_EQ(server.headers_.size(), 1U);
    EXPECT_EQ(server.headers_[0].field(":path"), "/resource");
    EXPECT_TRUE(server.ended(0));
}

TEST(Ruvia, http3_output_flushed_and_pending_fins_survive_block_reset_and_retirement) {
    // 1. output_flushed waits for DATA and reoffers uncommitted FIN.
    {
        http3_peers peers;
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
        EXPECT_TRUE(peers.client_.output_flushed(0));
        ASSERT_EQ(peers.client_.submit_data(0, "content").status_, ruvia::http_data_submit_status::complete);
        EXPECT_FALSE(peers.client_.output_flushed(0));
        ASSERT_TRUE(peers.to_server(server));
        EXPECT_EQ(server.data(0), "content");
        EXPECT_TRUE(peers.client_.output_flushed(0));

        ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
        ruvia::http3_stream_output out;
        ASSERT_EQ(peers.client_.peek_output(0, out).status_, ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(out.fin_ && out.stream_id_ == 0U && out.byte_size() == 0U && !peers.client_.output_flushed(0));
        ASSERT_EQ(peers.client_.block_stream(0), ruvia::http3_transport_status::accepted);
        EXPECT_EQ(peers.client_.peek_output(0, out).status_, ruvia::http3_transport_status::would_block);
        ASSERT_EQ(peers.client_.unblock_stream(0), ruvia::http3_transport_status::accepted);
        ASSERT_TRUE(peers.to_server(server));
        EXPECT_TRUE(server.ended(0) && peers.client_.output_flushed(0));
    }
    // 2. 12 pending FINs survive interleaved block, reset, and retirement.
    {
        http3_peers peers;
        http3_event_log server;
        auto& client = peers.client_;
        ruvia::http3_stream_output out;
        constexpr std::size_t count = 12;
        constexpr ruvia::http_stream_id last = (count - 1) * 4;
        for (ruvia::http_stream_id id = 0; id <= last; id += 4) {
            ASSERT_TRUE(peers.send_request(id, get_request_head, false, server));
            ASSERT_EQ(client.finish_stream(id), ruvia::http_finish_status::accepted);
            ASSERT_EQ(client.peek_output(0, out).status_, ruvia::http3_transport_status::accepted);
            ASSERT_TRUE(out.stream_id_ == id && out.fin_);
            ASSERT_EQ(client.block_stream(id), ruvia::http3_transport_status::accepted);
        }
        EXPECT_EQ(client.peek_output(0, out).status_, ruvia::http3_transport_status::would_block);
        for (ruvia::http_stream_id id = 0; id <= last; id += 4) {
            ASSERT_EQ(client.unblock_stream(id), ruvia::http3_transport_status::accepted);
        }
        ASSERT_EQ(client.peek_output(0, out).status_, ruvia::http3_transport_status::accepted);
        const auto deferred = out.stream_id_;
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
        ASSERT_EQ(client.unblock_stream(deferred), ruvia::http3_transport_status::accepted);
        ASSERT_TRUE(peers.to_server(server));
        EXPECT_TRUE(server.ended(deferred) && client.output_flushed(deferred));
        EXPECT_EQ(server.ends_.size(), count - 2);
    }
}

TEST(Ruvia, http3_fin_distinguishes_incomplete_stream_types_from_critical_streams_and_truncated_frames) {
    for (const bool separate_fin : {false, true}) {
        http3_peers peers;
        http3_event_log server;
        // A FIN before the complete stream type is legal, even partway through a varint.
        const auto prefix = receive_http3_wire(peers.server_, 14, "\x40", !separate_fin, peers.timestamp_, server);
        ASSERT_EQ(prefix.status_, ruvia::http3_transport_status::accepted);
        EXPECT_EQ(prefix.credit_bytes_, 1U);
        if (separate_fin) {
            ASSERT_EQ(receive_http3_wire(peers.server_, 14, {}, true, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
        }
        ASSERT_EQ(peers.server_.close_stream(14, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        EXPECT_TRUE(server.ended(0));

        // The same prefix at the start of an HTTP/3 frame is a truncated frame.
        auto response = wire_headers({{":status", "200"}});
        response.push_back('\x40');
        http3_event_log client;
        auto result = receive_http3_wire_response(peers, 0, response, !separate_fin, client);
        if (separate_fin) {
            ASSERT_EQ(result.status_, ruvia::http3_transport_status::accepted);
            result = receive_http3_wire_response(peers, 0, {}, true, client);
        }
        EXPECT_EQ(result.error_code_, ruvia::http3_error_code::frame_error);
        EXPECT_EQ(peers.client_.connection_error(), ruvia::http3_error_code::frame_error);
    }

    for (const char type : {'\0', '\x02', '\x03'}) {
        http3_peers peers;
        http3_event_log server;
        ASSERT_EQ(receive_http3_wire(peers.server_, 2, "\x40", false, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
        const auto result = receive_http3_wire(peers.server_, 2, std::string_view(&type, 1), true, peers.timestamp_, server);
        EXPECT_EQ(result.error_code_, ruvia::http3_error_code::closed_critical_stream);
        EXPECT_EQ(peers.server_.connection_error(), ruvia::http3_error_code::closed_critical_stream);
    }
}

TEST(Ruvia, http3_fin_prevents_reopening_an_untyped_or_ignored_stream) {
    for (const auto prefix : {std::string_view{}, std::string_view{"\x40"}, std::string_view{"\x21"}}) {
        http3_peers peers;
        http3_event_log log;
        auto& server = peers.server_;
        const auto first = receive_http3_wire(server, 14, prefix, true, peers.timestamp_, log);
        ASSERT_EQ(first.status_, ruvia::http3_transport_status::accepted);
        EXPECT_EQ(first.credit_bytes_, prefix.size());
        EXPECT_EQ(receive_http3_wire(server, 14, {}, true, peers.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
        // A late byte cannot turn the empty or partial type into a control stream.
        const auto late = receive_http3_wire(server, 14, std::string_view("\0", 1), false, peers.timestamp_, log);
        EXPECT_EQ(late.status_, ruvia::http3_transport_status::invalid_state);
        EXPECT_EQ(late.credit_bytes_, 0U);
        ASSERT_EQ(server.close_stream(14, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(peers.exchange_settings());
    }
}

TEST(Ruvia, http3_stopping_an_ignored_stream_preserves_its_type_until_retirement) {
    http3_peers peers;
    ASSERT_TRUE(peers.exchange_settings());
    auto& server = peers.server_;
    http3_event_log log;
    constexpr auto accepted = ruvia::http3_transport_status::accepted;
    ASSERT_EQ(receive_http3_wire(server, 14, "\x21", false, peers.timestamp_, log).status_, accepted);
    ASSERT_TRUE(has_local_action(log, 14, ruvia::http3_error_code::stream_creation_error, ruvia::http3_transport_action::stop_sending));
    ASSERT_EQ(server.shutdown_stream_read(14), accepted);
    log.clear();
    // The payload looks like another control stream, not a new stream type.
    const auto crossing = receive_http3_wire(server, 14, std::string_view("\0\x04\0", 3), false, peers.timestamp_, log);
    ASSERT_EQ(crossing.status_, accepted);
    EXPECT_EQ(crossing.credit_bytes_, 3U);
    EXPECT_TRUE(log.transport_actions_.empty());

    constexpr auto error = ruvia::http3_error_code::stream_creation_error;
    ASSERT_EQ(server.shutdown_stream_read(14, error), accepted);
    ASSERT_EQ(server.shutdown_stream_read(14, error), accepted);
    drain_events(server, log);
    ASSERT_EQ(log.transport_actions_.size(), 1U);
    EXPECT_EQ(log.transport_actions_.front().origin(), ruvia::http3_transport_action_origin::peer);
    EXPECT_EQ(receive_http3_wire(server, 14, "late", false, peers.timestamp_, log).status_, ruvia::http3_transport_status::invalid_state);
    ASSERT_EQ(server.close_stream(14, error, std::nullopt), accepted);
    EXPECT_FALSE(server.next_event());
}

TEST(Ruvia, http3_fin_does_not_mask_an_earlier_control_frame_error) {
    for (const bool fin : {false, true}) {
        auto client = ruvia::http3_connection::client();
        std::uint64_t timestamp = 1;
        http3_event_log log;
        // Reserved SETTINGS identifier followed by its value, before FIN.
        const std::string_view control("\0\x04\x02\x02\0", 5);
        const auto result = receive_http3_wire(client, 3, control, fin, timestamp, log);
        EXPECT_EQ(result.error_code_, ruvia::http3_error_code::settings_error);
        EXPECT_FALSE(client.peer_settings());

        // DATA before SETTINGS and DATA after SETTINGS are distinct errors
        // even when the transport delivers FIN with the frame.
        for (const bool settings : {false, true}) {
            auto server = ruvia::http3_connection::server();
            std::string wire(1, '\0');
            if (settings) {
                append_http3_wire_frame(wire, 4, {});
            }
            append_http3_wire_frame(wire, 0, {});
            const auto received = receive_http3_wire(server, 2, wire, fin, timestamp, log);
            EXPECT_EQ(received.error_code_, settings ? ruvia::http3_error_code::frame_unexpected : ruvia::http3_error_code::missing_settings);
            EXPECT_EQ(server.peer_settings().has_value(), settings);
        }
    }
}

TEST(Ruvia, http3_fin_before_request_headers_resets_only_the_response) {
    std::string padding;
    append_http3_wire_frame(padding, 0x21, "ignored");
    const std::string_view frame = padding;
    using chunks = std::pair<std::string_view, std::string_view>;
    for (const auto& [prefix, suffix] : {chunks{}, chunks{{}, frame}, chunks{frame.substr(0, 1), frame.substr(1)}, chunks{frame, {}}}) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log log;
        std::size_t credit = 0;
        if (!prefix.empty()) {
            const auto first = receive_http3_wire(peers.server_, 0, prefix, false, peers.timestamp_, log);
            ASSERT_EQ(first.status_, ruvia::http3_transport_status::accepted);
            EXPECT_TRUE(log.transport_actions_.empty());
            credit = first.credit_bytes_;
        }
        const auto last = receive_http3_wire(peers.server_, 0, suffix, true, peers.timestamp_, log);
        ASSERT_EQ(last.status_, ruvia::http3_transport_status::accepted);
        EXPECT_EQ(credit + last.credit_bytes_, prefix.size() + suffix.size());
        EXPECT_FALSE(log.names_message(0));
        ASSERT_EQ(log.transport_actions_.size(), 1U);
        EXPECT_TRUE(has_local_action(log, 0, ruvia::http3_error_code::request_incomplete, ruvia::http3_transport_action::reset_stream));
        ASSERT_EQ(peers.server_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
        drain_events(peers.server_, log);
        ASSERT_EQ(log.closes_.size(), 1U);
        EXPECT_EQ(log.closes_.front().source(), ruvia::http_stream_close_source::local);
        EXPECT_EQ(log.closes_.front().error(), ruvia::http3_error_code::request_incomplete);
        ASSERT_TRUE(peers.send_request(4, get_request_head, true, log));
        EXPECT_TRUE(log.ended(4));
    }

    // Neither a truncated extension nor an illegal frame sequence is an
    // incomplete request at a clean frame boundary.
    for (const bool truncated : {false, true}) {
        http3_peers peers;
        http3_event_log log;
        const auto wire = truncated ? padding.substr(0, padding.size() - 1) : wire_data("before headers");
        const auto result = receive_http3_wire(peers.server_, 0, wire, true, peers.timestamp_, log);
        EXPECT_EQ(result.status_, ruvia::http3_transport_status::protocol_error);
        EXPECT_EQ(result.error_code_, truncated ? ruvia::http3_error_code::frame_error : ruvia::http3_error_code::frame_unexpected);
        EXPECT_TRUE(log.transport_actions_.empty());
    }
}

TEST(Ruvia, http3_fin_before_final_response_rejects_only_the_incomplete_exchange) {
    for (const bool interim : {false, true}) {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
        ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));
        if (interim) {
            const auto hints = wire_headers({{":status", "103"}});
            ASSERT_EQ(receive_http3_wire_response(peers, 0, hints, false, client).status_, ruvia::http3_transport_status::accepted);
            ASSERT_EQ(client.headers_.size(), 1U);
            EXPECT_EQ(client.headers_.front().status_, ruvia::http_received_status{103});
        }
        ASSERT_EQ(receive_http3_wire_response(peers, 0, {}, true, client).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(client.transport_actions_.size(), 1U);
        EXPECT_TRUE(has_local_action(client, 0, ruvia::http3_error_code::message_error, ruvia::http3_transport_action::reset_stream));
        EXPECT_FALSE(client.ended(0));
        ASSERT_EQ(receive_http3_wire_response(peers, 4, wire_headers({{":status", "204"}}), true, client).status_, ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(client.ended(4));
    }
}

TEST(Ruvia, http3_push_errors_distinguish_invalid_ids_from_forbidden_streams_and_frames) {
    using error = ruvia::http3_error_code;
    // On an unknown stream, a payload resembling a push stream header is opaque.
    {
        http3_peers peers;
        http3_event_log log;
        ASSERT_EQ(receive_http3_wire(peers.client_, 15, "\x21", false, peers.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
        EXPECT_EQ(receive_http3_wire(peers.client_, 15, std::string_view("\x01\0", 2), true, peers.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(peers.exchange_settings());
    }
    for (const bool client : {false, true}) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        auto& receiver = client ? peers.client_ : peers.server_;
        const auto stream = client ? 15U : 14U;
        http3_event_log log;
        ASSERT_EQ(receive_http3_wire(receiver, stream, "\x40", false, peers.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
        const auto result = receive_http3_wire(receiver, stream, std::string_view("\x01\0", 2), false, peers.timestamp_, log);
        EXPECT_EQ(result.error_code_, client ? error::id_error : error::stream_creation_error);
    }
    for (const bool client : {false, true}) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        auto& receiver = client ? peers.client_ : peers.server_;
        const auto control = client ? 3U : 2U;
        http3_event_log log;
        // This implementation grants no push credit and promises no push IDs.
        ASSERT_EQ(receive_http3_wire(receiver, control, "\x03", false, peers.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
        EXPECT_EQ(receive_http3_wire(receiver, control, std::string_view("\x01\0", 2), false, peers.timestamp_, log).error_code_, error::id_error);
    }
    std::string promise;
    append_http3_wire_frame(promise, 0x05, std::string_view("\0\0\0\xd1\xd7\xc1\x50\x01x", 9));
    for (const bool client : {false, true}) {
        http3_peers peers;
        http3_event_log log;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, log));
        auto& receiver = client ? peers.client_ : peers.server_;
        EXPECT_EQ(receive_http3_wire(receiver, 0, promise, false, peers.timestamp_, log).error_code_, client ? error::id_error : error::frame_unexpected);
    }
}

TEST(Ruvia, http3_push_and_priority_ids_must_fit_the_declared_payload) {
    using error = ruvia::http3_error_code;
    for (const bool split : {false, true}) {
        const auto check = [split](std::uint64_t type, std::string_view payload, error expected) {
            http3_peers peers;
            http3_event_log log;
            const bool promise = type == 0x05;
            ASSERT_TRUE(peers.send_request(0, get_request_head, false, log));
            auto& receiver = promise ? peers.client_ : peers.server_;
            const auto stream = promise ? 0U : 2U;
            std::string wire;
            append_http3_wire_frame(wire, type, payload);
            std::string_view remaining(wire);
            if (split) {
                const auto header = remaining.substr(0, wire.size() - payload.size());
                const auto first = receive_http3_wire(receiver, stream, header, false, peers.timestamp_, log);
                ASSERT_EQ(first.status_, ruvia::http3_transport_status::accepted);
                EXPECT_EQ(first.credit_bytes_, header.size());
                remaining.remove_prefix(header.size());
            }
            EXPECT_EQ(receive_http3_wire(receiver, stream, remaining, false, peers.timestamp_, log).error_code_, expected);
            EXPECT_EQ(receiver.connection_error(), expected);
        };
        check(0x03, "\x40", error::frame_error);
        check(0x03, "\x01\x01", error::frame_error);
        check(0x03, "\x40\x01", error::id_error);
        check(0x05, "\x80\x01", error::frame_error);
        check(0xf0700, "\x40", error::frame_error);
        check(0xf0701, "\x40", error::frame_error);
    }
}

TEST(Ruvia, http3_push_id_split_across_payload_chunks_distinguishes_fin_from_invalid_id) {
    for (const bool truncated : {false, true}) {
        http3_peers peers;
        http3_event_log log;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, log));
        // PUSH_PROMISE with a four-byte ID. Its width fits the declared
        // payload, but the first three bytes are not a complete ID.
        const auto first = receive_http3_wire(peers.client_, 0, "\x05\x06\x80", false, peers.timestamp_, log);
        ASSERT_EQ(first.status_, ruvia::http3_transport_status::accepted);
        EXPECT_EQ(first.credit_bytes_, 3U);
        const auto next = receive_http3_wire(peers.client_, 0, "\x01\x02", truncated, peers.timestamp_, log);
        if (truncated) {
            EXPECT_EQ(next.error_code_, ruvia::http3_error_code::frame_error);
        } else {
            ASSERT_EQ(next.status_, ruvia::http3_transport_status::accepted);
            EXPECT_EQ(next.credit_bytes_, 2U);
            EXPECT_EQ(receive_http3_wire(peers.client_, 0, std::string_view("\x03\0\0", 3), true, peers.timestamp_, log).error_code_, ruvia::http3_error_code::id_error);
        }
    }
}

TEST(Ruvia, http3_priority_updates_reject_wrong_streams_before_reading_the_target) {
    for (const auto type : {0xf0700U, 0xf0701U}) {
        std::string wire;
        append_http3_wire_frame(wire, type, std::string_view("\0", 1));
        wire.pop_back();  // Only the frame header has arrived.
        for (const bool client : {false, true}) {
            http3_peers peers;
            http3_event_log log;
            ASSERT_TRUE(peers.send_request(0, get_request_head, false, log));
            auto& receiver = client ? peers.client_ : peers.server_;
            EXPECT_EQ(receive_http3_wire(receiver, 0, wire, false, peers.timestamp_, log).error_code_, ruvia::http3_error_code::frame_unexpected);
        }
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log log;
        EXPECT_EQ(receive_http3_wire(peers.client_, 3, wire, false, peers.timestamp_, log).error_code_, ruvia::http3_error_code::frame_unexpected);
    }
}

TEST(Ruvia, http3_push_priority_update_requires_the_client_control_stream) {
    std::string wire;
    append_http3_wire_frame(wire, 0xf0701, std::string_view("\0u=1", 4));
    for (const bool client : {false, true}) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        auto& receiver = client ? peers.client_ : peers.server_;
        const auto control = client ? 3U : 2U;
        http3_event_log log;
        const auto split = std::string_view(wire).substr(0, 2);
        ASSERT_EQ(receive_http3_wire(receiver, control, split, false, peers.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
        const auto result = receive_http3_wire(receiver, control, std::string_view(wire).substr(split.size()), false, peers.timestamp_, log);
        EXPECT_EQ(result.error_code_, client ? ruvia::http3_error_code::frame_unexpected : ruvia::http3_error_code::id_error);
    }
    http3_peers peers;
    ASSERT_TRUE(peers.exchange_settings());
    http3_event_log log;
    wire.clear();
    append_http3_wire_frame(wire, 0xf0701, {});
    EXPECT_EQ(receive_http3_wire(peers.server_, 2, wire, false, peers.timestamp_, log).error_code_, ruvia::http3_error_code::frame_error);
}

TEST(Ruvia, http3_server_bidirectional_stream_is_forbidden_even_before_data) {
    constexpr auto error = ruvia::http3_error_code::request_cancelled;
    for (const bool reset : {false, true}) {
        auto client = ruvia::http3_connection::client();
        const auto status = reset ? client.shutdown_stream_read(5, error) : client.shutdown_stream_write(5, error);
        EXPECT_EQ(status, ruvia::http3_transport_status::protocol_error);
        EXPECT_EQ(client.connection_error(), ruvia::http3_error_code::stream_creation_error);
        EXPECT_FALSE(client.next_event());
    }
    auto client = ruvia::http3_connection::client();
    EXPECT_EQ(client.close_stream(1, error, std::nullopt), ruvia::http3_transport_status::protocol_error);
    EXPECT_EQ(client.connection_error(), ruvia::http3_error_code::stream_creation_error);
}

TEST(Ruvia, http3_unidirectional_feedback_requires_the_corresponding_stream_half) {
    http3_peers peers;
    const auto check = [&](ruvia::http3_connection& connection, ruvia::http_stream_id local, ruvia::http_stream_id peer) {
        constexpr auto invalid = ruvia::http3_transport_status::invalid_state;
        constexpr auto error = ruvia::http3_error_code::request_cancelled;
        const auto result = connection.read_stream(local, ruvia::byte_view{}, ruvia::http_stream_end::end_stream, peers.timestamp_++);
        EXPECT_EQ(result.status_, invalid);
        EXPECT_FALSE(result.error_code_);
        EXPECT_EQ(connection.shutdown_stream_read(local, error), invalid);
        EXPECT_EQ(connection.shutdown_stream_write(peer, error), invalid);
        EXPECT_EQ(connection.close_stream(local, error, std::nullopt), invalid);
        EXPECT_EQ(connection.close_stream(peer, std::nullopt, error), invalid);
        EXPECT_EQ(connection.block_stream(peer), invalid);
        EXPECT_EQ(connection.unblock_stream(peer), invalid);
        EXPECT_EQ(connection.acknowledge_output(peer, 1), invalid);
        EXPECT_FALSE(connection.next_event());
    };
    check(peers.client_, 2, 3);
    check(peers.server_, 3, 2);
    ASSERT_TRUE(peers.exchange_settings());
    EXPECT_TRUE(peers.client_.peer_settings());
    EXPECT_TRUE(peers.server_.peer_settings());
}

TEST(Ruvia, http3_transport_errors_must_fit_a_quic_varint_before_retirement) {
    http3_peers peers;
    http3_event_log log;
    ASSERT_TRUE(peers.send_request(0, get_request_head, false, log));
    auto& server = peers.server_;
    constexpr auto invalid = ruvia::http3_transport_status::invalid_state;
    constexpr auto overflow = static_cast<ruvia::http3_error_code>(std::uint64_t{1} << 62);
    constexpr auto largest = static_cast<ruvia::http3_error_code>((std::uint64_t{1} << 62) - 1);
    EXPECT_EQ(server.shutdown_stream_read(0, overflow), invalid);
    EXPECT_EQ(server.shutdown_stream_write(0, overflow), invalid);
    EXPECT_EQ(server.close_stream(0, overflow, std::nullopt), invalid);
    EXPECT_EQ(server.close_stream(0, std::nullopt, overflow), invalid);
    EXPECT_FALSE(server.next_event());
    ASSERT_EQ(server.shutdown_stream_read(0, largest), ruvia::http3_transport_status::accepted);
    drain_events(server, log);
    ASSERT_EQ(log.transport_actions_.size(), 1U);
    EXPECT_EQ(log.transport_actions_.front().received_error(), largest);
}

TEST(Ruvia, http3_critical_stream_termination_and_transport_feedback) {
    // 1. Critical stream closure is a connection error.
    {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        ASSERT_TRUE(peers.server_.peer_settings());
        constexpr auto err = ruvia::http3_error_code::closed_critical_stream;
        EXPECT_EQ(peers.server_.shutdown_stream_read(2, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::protocol_error);
        EXPECT_EQ(peers.server_.connection_error(), err);
        EXPECT_FALSE(peers.server_.next_event());
        EXPECT_EQ(peers.client_.shutdown_stream_write(2, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::protocol_error);
        ruvia::http3_stream_output out;
        const auto res = peers.client_.peek_output(64, out);
        EXPECT_EQ(res.status_, ruvia::http3_transport_status::closed);
        EXPECT_EQ(res.error_code_, err);
    }
    // 2. block/unblock gates request output.
    {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        ASSERT_EQ(peers.client_.submit_request_head(0, get_request_head), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.client_.block_stream(0), ruvia::http3_transport_status::accepted);
        http3_event_log received;
        ASSERT_TRUE(peers.to_server(received));
        EXPECT_TRUE(received.headers_.empty());
        ASSERT_EQ(peers.client_.unblock_stream(0), ruvia::http3_transport_status::accepted);
        ASSERT_TRUE(peers.to_server(received));
        EXPECT_EQ(received.headers_.size(), 1U);
        EXPECT_TRUE(received.ended(0));
    }
    // 3. Peer shutdown preserves direction, error code, and reserved grease error codes.
    for (const bool recv_reset : {false, true}) {
        http3_peers peers;
        http3_event_log received, log;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, received));
        auto& conn = peers.client_;
        ASSERT_EQ(recv_reset ? conn.shutdown_stream_read(0, ruvia::http3_error_code::request_cancelled) : conn.shutdown_stream_write(0, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
        drain_events(conn, log);
        ASSERT_EQ(log.transport_actions_.size(), 1U);
        EXPECT_EQ(log.transport_actions_[0].origin(), ruvia::http3_transport_action_origin::peer);
        EXPECT_EQ(log.transport_actions_[0].action(), recv_reset ? ruvia::http3_transport_action::reset_stream : ruvia::http3_transport_action::stop_sending);
        EXPECT_EQ(conn.finish_stream(0), recv_reset ? ruvia::http_finish_status::accepted : ruvia::http_finish_status::closed);
        if (!recv_reset) {
            ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
            http3_event_log resp;
            ASSERT_TRUE(peers.to_client(resp));
            EXPECT_TRUE(resp.ended(0));
        }
        ASSERT_EQ(conn.shutdown_stream_read(0), ruvia::http3_transport_status::accepted);
        EXPECT_FALSE(conn.next_event());
        EXPECT_EQ(conn.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);

        // Server preserves unknown grease error codes across action and close_stream.
        http3_peers p2;
        http3_event_log s2, l2;
        ASSERT_TRUE(p2.send_request(0, get_request_head, false, s2));
        ASSERT_EQ(recv_reset ? p2.server_.shutdown_stream_read(0, reserved_error) : p2.server_.shutdown_stream_write(0, reserved_error), ruvia::http3_transport_status::accepted);
        drain_events(p2.server_, l2);
        ASSERT_EQ(l2.transport_actions_.size(), 1U);
        EXPECT_EQ(l2.transport_actions_[0].received_error(), reserved_error);
        EXPECT_EQ(l2.transport_actions_[0].error(), ruvia::http3_error_code::no_error);
        ASSERT_EQ(p2.server_.close_stream(0, reserved_error, reserved_error), ruvia::http3_transport_status::accepted);
        l2.clear();
        drain_events(p2.server_, l2);
        ASSERT_EQ(l2.closes_.size(), 1U);
        EXPECT_EQ(l2.closes_[0].received_error(), reserved_error);
        EXPECT_EQ(l2.closes_[0].error(), ruvia::http3_error_code::no_error);
        EXPECT_EQ(l2.closes_[0].source(), ruvia::http_stream_close_source::peer);
    }
}

TEST(Ruvia, http3_qpack_forwarded_static_match_is_a_never_indexed_literal) {
    http3_peers peers({.settings_ = {.qpack_max_dtable_capacity_ = 0}});
    ASSERT_TRUE(peers.exchange_settings());
    ASSERT_EQ(peers.client_.submit_request_head(0, {.authority_ = "example.test", .field_source_ = ruvia::http_request_field_source::forwarded}), ruvia::http_submit_status::accepted);
    ruvia::http3_stream_output out;
    ASSERT_EQ(peers.client_.peek_output(65536, out).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(out.stream_id_, 0U);
    std::vector<std::byte> bytes;
    for (std::size_t i = 0; i < out.buffer_count_; ++i) {
        bytes.insert(bytes.end(), out.buffers_[i].begin(), out.buffers_[i].end());
    }
    // Short HEADERS frame, zero Required Insert Count and Delta Base.
    // :method GET has an exact static match but must still carry N (§4.5.4).
    ASSERT_GE(bytes.size(), 5U);
    ASSERT_EQ(bytes[0], std::byte{1});
    ASSERT_EQ(std::to_integer<unsigned>(bytes[1]), bytes.size() - 2);
    EXPECT_EQ(bytes[2], std::byte{0});
    EXPECT_EQ(bytes[3], std::byte{0});
    EXPECT_EQ(std::to_integer<unsigned>(bytes[4]) & 0xf0U, 0x70U);
}

TEST(Ruvia, http3_qpack_zero_maximum_allows_encoder_stream_but_not_capacity_updates) {
    for (const bool server : {false, true}) {
        for (const bool split : {false, true}) {
            http3_peers peers({.settings_ = {.qpack_max_dtable_capacity_ = 0}}, {.settings_ = {.qpack_max_dtable_capacity_ = 0}});
            auto& receiver = server ? peers.server_ : peers.client_;
            const auto stream = server ? 6U : 7U;
            http3_event_log log;
            // Non-minimal stream type 0x02, then Set Dynamic Table Capacity(0).
            constexpr std::string_view wire = "\x40\x02\x20";
            if (split) {
                for (const char& byte : wire.substr(0, 2)) {
                    const auto read = receive_http3_wire(receiver, stream, std::string_view(&byte, 1), false, peers.timestamp_, log);
                    ASSERT_EQ(read.status_, ruvia::http3_transport_status::accepted);
                    EXPECT_EQ(read.credit_bytes_, 1U);
                }
            }
            const auto result = receive_http3_wire(receiver, stream, split ? wire.substr(2) : wire, false, peers.timestamp_, log);
            EXPECT_EQ(result.status_, ruvia::http3_transport_status::protocol_error);
            EXPECT_EQ(result.error_code_, ruvia::http3_error_code::qpack_encoder_stream_error);
            EXPECT_EQ(receiver.connection_error(), result.error_code_);
        }
    }
}

TEST(Ruvia, http3_qpack_deferred_data_is_owned_when_direct_data_is_borrowed) {
    http3_peers peers;
    ASSERT_TRUE(peers.exchange_settings());
    ASSERT_EQ(peers.client_.submit_request_head(0, {.method_ = "POST", .authority_ = "qpack-deferred.example", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming()}), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_data(0, "deferred").status_, ruvia::http_data_submit_status::complete);

    constexpr ruvia::http_stream_id client_encoder = 6;
    std::vector<std::byte> encoder_bytes;
    bool delivered_req = false;
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        ruvia::http3_stream_output out;
        const auto res = peers.client_.peek_output(1024, out);
        if (res.status_ == ruvia::http3_transport_status::would_block) {
            break;
        }
        ASSERT_EQ(res.status_, ruvia::http3_transport_status::accepted);
        const auto size = out.byte_size();
        ASSERT_EQ(peers.client_.commit_output(out.stream_id_, size), ruvia::http3_transport_status::accepted);
        std::vector<std::byte> bytes;
        for (const auto buf : std::span(out.buffers_).first(out.buffer_count_)) {
            bytes.insert(bytes.end(), buf.begin(), buf.end());
        }
        if (out.stream_id_ == client_encoder) {
            encoder_bytes.insert(encoder_bytes.end(), bytes.begin(), bytes.end());
        } else {
            ASSERT_EQ(out.stream_id_, 0U);
            ASSERT_EQ(peers.server_.read_stream(0, bytes, ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
            delivered_req = true;
        }
        ASSERT_EQ(peers.client_.acknowledge_output(out.stream_id_, size), ruvia::http3_transport_status::accepted);
    }
    ASSERT_TRUE(delivered_req && !encoder_bytes.empty() && !peers.server_.next_event());
    ASSERT_EQ(peers.server_.read_stream(client_encoder, encoder_bytes, ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
    std::string data;
    while (auto ev = peers.server_.next_event()) {
        if (const auto* b = ev->data()) {
            ASSERT_TRUE(b->owns_bytes());
            data.append(b->text());
        }
    }
    EXPECT_EQ(data, "deferred");

    http3_event_log server;
    ASSERT_EQ(peers.client_.submit_data(0, "direct", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
    ASSERT_TRUE(peers.to_server([&](const ruvia::http3_event& ev) {
        if (const auto* b = ev.data()) {
            EXPECT_FALSE(b->owns_bytes());
        }
        server(ev);
    }));
    EXPECT_EQ(server.data(0), "direct");
    EXPECT_TRUE(server.ended(0));
}

TEST(Ruvia, http3_qpack_blocked_stream_limit_precedes_the_buffered_section_budget) {
    for (const bool fragmented : {false, true}) {
        http3_peers peers({}, {.settings_ = {.qpack_max_dtable_capacity_ = 4096, .qpack_blocked_streams_ = 1}});
        http3_event_log requests, responses;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, requests));
        ASSERT_TRUE(peers.send_request(4, get_request_head, true, requests));

        // Both responses need insertion 1. The second prefix already exceeds
        // the negotiated limit, regardless of how much follows in this read.
        std::string section("\x02\0\xd9\x80", 4);
        std::string wire;
        append_http3_wire_frame(wire, 1, section);
        ASSERT_EQ(receive_http3_wire_response(peers, 0, wire, true, responses).status_, ruvia::http3_transport_status::accepted);
        wire.clear();
        section.append(128 * 1024, static_cast<char>(0x80));
        append_http3_wire_frame(wire, 1, section);
        const auto size = fragmented ? wire.size() - section.size() + 2 : wire.size();
        const auto result = receive_http3_wire_response(peers, 4, std::string_view(wire).substr(0, size), !fragmented, responses);
        EXPECT_EQ(result.error_code_, ruvia::http3_error_code::qpack_decompression_failed);
        EXPECT_FALSE(responses.names_message(0) || responses.names_message(4));
    }
}

TEST(Ruvia, http3_qpack_blocked_section_budget_fails_before_waiting_for_the_encoder) {
    constexpr std::size_t field_limit = 64 * 1024;
    // Required Insert Count 1, Base 1, static :status 200 and dynamic references.
    std::string section("\x02\0\xd9", 3);
    section.append(2 * field_limit, static_cast<char>(0x80));
    std::string wire;
    append_http3_wire_frame(wire, 1, section);
    for (const bool fragmented : {false, true}) {
        http3_peers peers({}, {.settings_ = {.max_field_section_size_ = field_limit, .qpack_max_dtable_capacity_ = 4096, .qpack_blocked_streams_ = 1}});
        http3_event_log request, response;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
        std::string_view input(wire);
        if (fragmented) {
            ASSERT_EQ(receive_http3_wire_response(peers, 0, input.substr(0, 32), false, response).status_, ruvia::http3_transport_status::accepted);
            input.remove_prefix(32);
        }
        const auto result = receive_http3_wire_response(peers, 0, input, true, response);
        EXPECT_EQ(result.error_code_, ruvia::http3_error_code::excessive_load);
        EXPECT_EQ(peers.client_.connection_error(), ruvia::http3_error_code::excessive_load);
        EXPECT_FALSE(response.names_message(0));
    }
}

TEST(Ruvia, http3_qpack_literal_limits_report_the_failing_instruction_or_field_section) {
    // The name exceeds the QPACK decoder's literal limit but fits both
    // the advertised field section size and the dynamic table.
    const std::string name(1024, 'x');
    for (const bool blocked : {false, true}) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log request, response;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
        // Static :status 200, optionally preceded by a nonzero Required
        // Insert Count and followed by a reference to dynamic entry 0.
        std::string section = blocked ? std::string("\x02\0\xd9\x80", 4) : std::string("\0\0\xd9", 3);
        append_qpack_integer(section, name.size(), 3, 0x20);
        section.append(name).push_back('\0');
        std::string wire;
        append_http3_wire_frame(wire, 1, section);
        auto result = receive_http3_wire_response(peers, 0, wire, true, response);
        if (blocked) {
            ASSERT_EQ(result.status_, ruvia::http3_transport_status::accepted);
            std::string encoder;
            append_qpack_integer(encoder, 4096, 5, 0x20);
            encoder.append("\x41x\x01y");
            result = receive_http3_wire(peers.client_, 7, encoder, false, peers.timestamp_, response);
        }
        EXPECT_EQ(result.error_code_, ruvia::http3_error_code::qpack_decompression_failed);
        EXPECT_FALSE(response.names_message(0));
    }

    http3_peers peers;
    ASSERT_TRUE(peers.exchange_settings());
    http3_event_log log;
    std::string encoder;
    append_qpack_integer(encoder, 4096, 5, 0x20);
    append_qpack_integer(encoder, name.size(), 5, 0x40);
    encoder.append(name).push_back('\0');
    const auto result = receive_http3_wire(peers.client_, 7, encoder, false, peers.timestamp_, log);
    EXPECT_EQ(result.error_code_, ruvia::http3_error_code::qpack_encoder_stream_error);
}

TEST(Ruvia, http3_forbidden_request_stream_frames_do_not_wait_for_qpack) {
    for (const bool client : {false, true}) {
        for (const auto type : {0x02U, 0x03U, 0x04U, 0x05U, 0x06U, 0x07U, 0x08U, 0x09U, 0x0dU}) {
            if (client && type == 0x05) {
                continue;  // A server can send PUSH_PROMISE on a request stream.
            }
            http3_peers peers;
            ASSERT_TRUE(peers.exchange_settings());
            http3_event_log log;
            if (client) {
                ASSERT_TRUE(peers.send_request(0, get_request_head, true, log));
            }
            auto& receiver = client ? peers.client_ : peers.server_;
            // Required Insert Count 1. No encoder instructions will arrive.
            std::string wire;
            append_http3_wire_frame(wire, 1, std::string_view("\x02\0\x80", 3));
            append_http3_wire_frame(wire, 0x21, "padding");
            ASSERT_EQ(receive_http3_wire(receiver, 0, wire, false, peers.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
            ASSERT_TRUE(receiver.header_block_in_progress());
            wire.clear();
            append_http3_wire_frame(wire, type, std::string_view("\0", 1));
            const auto result = receive_http3_wire(receiver, 0, wire, false, peers.timestamp_, log);
            EXPECT_EQ(result.error_code_, ruvia::http3_error_code::frame_unexpected) << type;
            EXPECT_FALSE(receiver.peer_draining());
        }
    }
}

TEST(Ruvia, http3_premature_data_precedes_later_qpack_field_limit_errors) {
    for (const bool interim : {false, true}) {
        http3_peers peers({}, {.settings_ = {.max_field_section_size_ = 256}});
        http3_event_log request, response;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
        std::string wire;
        if (interim) {
            wire = wire_headers({{":status", "103"}});
        }
        // An empty DATA frame is still invalid. A later field section in
        // the same read must not replace the frame error with EXCESSIVE_LOAD.
        wire += wire_data("");
        wire += wire_headers({{":status", "200"}, {"x-large", std::string(256, 'x')}});
        const auto result = receive_http3_wire_response(peers, 0, wire, false, response);
        EXPECT_EQ(result.error_code_, ruvia::http3_error_code::frame_unexpected);
        EXPECT_FALSE(response.ended(0));
    }
}

TEST(Ruvia, http3_data_and_headers_after_trailers_do_not_wait_for_qpack) {
    for (const bool client : {false, true}) {
        for (const bool data : {false, true}) {
            http3_peers peers;
            ASSERT_TRUE(peers.exchange_settings());
            http3_event_log log;
            auto& receiver = client ? peers.client_ : peers.server_;
            std::string wire;
            if (client) {
                http3_event_log request;
                ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
                wire = wire_headers({{":status", "103"}}) + wire_headers({{":status", "200"}});
                // The trailer section itself waits for the first insertion.
                append_http3_wire_frame(wire, 1, std::string_view("\x02\0\x80", 3));
            } else {
                // Even with a blocked initial request, the second HEADERS
                // can only be trailers.
                append_http3_wire_frame(wire, 1, std::string_view("\x02\0\x80", 3));
                wire += wire_headers({});
            }
            append_http3_wire_frame(wire, 0x21, "padding");
            ASSERT_EQ(receive_http3_wire(receiver, 0, wire, false, peers.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
            ASSERT_TRUE(receiver.header_block_in_progress());
            const auto invalid = data ? wire_data("") : wire_headers({});
            const auto result = receive_http3_wire(receiver, 0, invalid, false, peers.timestamp_, log);
            EXPECT_EQ(result.error_code_, ruvia::http3_error_code::frame_unexpected);
            EXPECT_FALSE(log.ended(0));
        }
    }
}

TEST(Ruvia, http3_unblocking_final_response_rechecks_frames_after_still_blocked_trailers) {
    for (const bool data : {false, true}) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log request, response;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
        std::string wire;
        // Until insertion 1, the first section could be interim. Insertion 2
        // is not needed to recognize a frame following the trailer section.
        append_http3_wire_frame(wire, 1, std::string_view("\x02\0\xd9\x80", 4));
        append_http3_wire_frame(wire, 1, std::string_view("\x03\0\x80", 3));
        wire += data ? wire_data("late") : wire_headers({});
        ASSERT_EQ(receive_http3_wire_response(peers, 0, wire, false, response).status_, ruvia::http3_transport_status::accepted);
        std::string encoder;
        append_qpack_integer(encoder, 4096, 5, 0x20);
        encoder.append("\x41x\x01y");
        const auto result = receive_http3_wire(peers.client_, 7, encoder, false, peers.timestamp_, response);
        EXPECT_EQ(result.error_code_, ruvia::http3_error_code::frame_unexpected);
        EXPECT_FALSE(response.ended(0));
    }
}

TEST(Ruvia, http3_headers_require_a_qpack_prefix_even_for_empty_trailers) {
    for (const bool blocked : {false, true}) {
        for (const auto prefix : {std::string_view{}, std::string_view("\0", 1)}) {
            http3_peers peers;
            http3_event_log request, response;
            ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
            std::string wire;
            if (blocked) {
                // Required Insert Count 1; the next frame's prefix is independent.
                append_http3_wire_frame(wire, 1, std::string_view("\x02\0\xd9\x80", 4));
            } else {
                wire = wire_headers({{":status", "200"}});
            }
            append_http3_wire_frame(wire, 1, prefix);
            const auto result = receive_http3_wire_response(peers, 0, wire, true, response);
            EXPECT_EQ(result.error_code_, ruvia::http3_error_code::qpack_decompression_failed);
            EXPECT_FALSE(response.ended(0));
        }
    }

    http3_peers peers;
    http3_event_log request, response;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
    const auto valid = wire_headers({{":status", "200"}}) + wire_headers({});
    ASSERT_EQ(receive_http3_wire_response(peers, 0, valid, true, response).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(response.ended(0));
    ASSERT_TRUE(peers.send_request(4, get_request_head, true, request));
    ASSERT_EQ(receive_http3_wire_response(peers, 4, "\x01", false, response).status_, ruvia::http3_transport_status::accepted);
    EXPECT_EQ(receive_http3_wire_response(peers, 4, std::string_view("\0", 1), true, response).error_code_, ruvia::http3_error_code::qpack_decompression_failed);
    EXPECT_FALSE(response.ended(4));
}

TEST(Ruvia, http3_unblocking_interim_response_preserves_final_head_data_and_trailers) {
    http3_peers peers;
    ASSERT_TRUE(peers.exchange_settings());
    http3_event_log request, response;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
    std::string wire;
    append_http3_wire_frame(wire, 1, std::string_view("\x02\0\xd8\x80", 4));
    append_http3_wire_frame(wire, 1, std::string_view("\x03\0\xd9\x80", 4));
    wire += wire_data("body") + wire_headers({{"etag", "\"v1\""}});
    ASSERT_EQ(receive_http3_wire_response(peers, 0, wire, true, response).status_, ruvia::http3_transport_status::accepted);

    std::string encoder;
    append_qpack_integer(encoder, 4096, 5, 0x20);
    encoder.append("\x41x\x01y");
    ASSERT_EQ(receive_http3_wire(peers.client_, 7, encoder, false, peers.timestamp_, response).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(response.headers_.size(), 1U);
    EXPECT_EQ(response.headers_.front().status_, ruvia::http_received_status{103});
    ASSERT_EQ(receive_http3_wire(peers.client_, 7, "\x41x\x01z", false, peers.timestamp_, response).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(response.headers_.size(), 2U);
    EXPECT_EQ(response.headers_.back().field("x"), "z");
    EXPECT_EQ(response.data(0), "body");
    ASSERT_NE(response.end(0), nullptr);
    EXPECT_EQ(response.end(0)->field("etag"), "\"v1\"");
}

TEST(Ruvia, http3_qpack_resumption_isolates_fin_after_interim_response) {
    http3_peers peers;
    ASSERT_TRUE(peers.exchange_settings());
    http3_event_log request, response;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
    ASSERT_TRUE(peers.send_request(4, get_request_head, true, request));

    // Both 103 responses depend on the same insertion. Only stream 0 has FIN.
    std::string hints;
    append_http3_wire_frame(hints, 1, std::string_view("\x02\0\xd8\x80", 4));
    for (const auto id : {0U, 4U}) {
        ASSERT_EQ(receive_http3_wire_response(peers, id, hints, id == 0, response).status_, ruvia::http3_transport_status::accepted);
    }
    ASSERT_TRUE(response.headers_.empty());
    std::string encoder;
    append_qpack_integer(encoder, 4096, 5, 0x20);
    encoder.append("\x41x\x01y");
    ASSERT_EQ(receive_http3_wire(peers.client_, 7, encoder, false, peers.timestamp_, response).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(has_local_message_error(response, 0, true));
    EXPECT_FALSE(response.ended(0));
    ASSERT_EQ(response.headers_.size(), 1U);
    EXPECT_EQ(response.headers_.front().status_, ruvia::http_received_status{103});
    ASSERT_EQ(receive_http3_wire_response(peers, 4, wire_headers({{":status", "204"}}), true, response).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(response.ended(4));
}

TEST(Ruvia, http3_quic_retirement_preserves_a_complete_qpack_blocked_response) {
    http3_peers peers({.settings_ = {.enable_h3_datagram_ = true}}, {.settings_ = {.enable_h3_datagram_ = true}});
    ASSERT_TRUE(peers.exchange_settings());
    http3_event_log request, response;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
    // Required Insert Count 1, Base 1, static :status 200 and dynamic index 0.
    std::string wire;
    append_http3_wire_frame(wire, 1, std::string_view("\x02\0\xd9\x80", 4));
    wire += wire_data("body");
    ASSERT_EQ(receive_http3_wire_response(peers, 0, wire, true, response).status_, ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(response.headers_.empty());
    // A transport cannot extend the final size while the response is blocked.
    EXPECT_EQ(receive_http3_wire_response(peers, 0, wire_data("late"), false, response).status_, ruvia::http3_transport_status::invalid_state);
    // RFC 9297 §2.1: FIN closes the receive side even before QPACK unblocks.
    // A late datagram on this GET must not cause a stream error.
    constexpr std::array<std::byte, 1> datagram{};
    ASSERT_EQ(peers.client_.read_datagram(datagram).status_, ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(peers.client_.next_event());
    ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.client_.header_block_in_progress());
    constexpr auto cancelled = ruvia::http3_error_code::request_cancelled;
    ASSERT_EQ(peers.client_.shutdown_stream_read(0, cancelled), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.client_.close_stream(0, cancelled, std::nullopt), ruvia::http3_transport_status::accepted);
    ASSERT_FALSE(peers.client_.next_event());
    ASSERT_EQ(peers.client_.finish_drain(), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_server(request));
    EXPECT_FALSE(peers.client_.drained());

    std::string encoder;
    append_qpack_integer(encoder, 4096, 5, 0x20);
    encoder.append("\x41x\x01y");
    ASSERT_EQ(receive_http3_wire(peers.client_, 7, encoder, false, peers.timestamp_, response).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(response.sequence_, "HDE");
    EXPECT_EQ(response.headers_.front().field("x"), "y");
    EXPECT_EQ(response.data(0), "body");
    EXPECT_FALSE(peers.client_.header_block_in_progress());
    EXPECT_TRUE(peers.client_.drained());
}

TEST(Ruvia, http3_cancel_after_fin_abandons_blocked_qpack_without_stopping_the_closed_half) {
    using code = ruvia::http3_error_code;
    for (const auto error : {code::request_cancelled, code::request_rejected}) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log request, response;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
        std::string wire;
        append_http3_wire_frame(wire, 1, std::string_view("\x02\0\xd9\x80", 4));
        ASSERT_EQ(receive_http3_wire_response(peers, 0, wire, true, response).status_, ruvia::http3_transport_status::accepted);
        ASSERT_TRUE(peers.client_.header_block_in_progress());
        ASSERT_EQ(peers.client_.close_stream(0, error, std::nullopt), ruvia::http3_transport_status::accepted);
        drain_events(peers.client_, response);
        ASSERT_EQ(response.sequence_, "C");
        EXPECT_EQ(response.closes_.front().error(), error);
        EXPECT_FALSE(peers.client_.header_block_in_progress());

        // A late insertion cannot revive the abandoned response.
        std::string encoder;
        append_qpack_integer(encoder, 4096, 5, 0x20);
        encoder.append("\x41x\x01y");
        ASSERT_EQ(receive_http3_wire(peers.client_, 7, encoder, false, peers.timestamp_, response).status_, ruvia::http3_transport_status::accepted);
        EXPECT_FALSE(response.names_message(0));
    }
}

TEST(Ruvia, http3_stop_before_first_request_byte_discards_crossing_qpack_without_blocking) {
    http3_peers peers({.settings_ = {.qpack_blocked_streams_ = 1}});
    ASSERT_TRUE(peers.exchange_settings());
    auto& server = peers.server_;
    constexpr auto accepted = ruvia::http3_transport_status::accepted;
    ASSERT_EQ(server.shutdown_stream_read(0), accepted);

    // Required Insert Count 1. The insertion is still in flight, as are
    // the request bytes on the stream whose references we just released.
    std::string wire;
    append_http3_wire_frame(wire, 1, std::string_view("\x02\0\xd1\xd7\xc1\x50\x01x\x80", 9));
    http3_event_log log;
    const auto discarded = receive_http3_wire(server, 0, wire, true, peers.timestamp_, log);
    ASSERT_EQ(discarded.status_, accepted);
    EXPECT_EQ(discarded.credit_bytes_, wire.size());
    EXPECT_FALSE(log.names_message(0));
    EXPECT_EQ(receive_http3_wire(server, 0, "late", false, peers.timestamp_, log).status_, ruvia::http3_transport_status::invalid_state);

    // The only blocked-stream slot remains available for a live request.
    ASSERT_EQ(receive_http3_wire(server, 4, wire, true, peers.timestamp_, log).status_, accepted);
    std::string encoder;
    append_qpack_integer(encoder, 4096, 5, 0x20);
    encoder.append("\x41x\x01y");
    ASSERT_EQ(receive_http3_wire(server, 6, encoder, false, peers.timestamp_, log).status_, accepted);
    EXPECT_TRUE(log.ended(4));
    EXPECT_FALSE(log.names_message(0));
}

TEST(Ruvia, http3_reset_first_reported_at_retirement_cancels_incomplete_qpack) {
    // A partial field section and a QPACK-blocked one each need one cancellation.
    for (const auto wire : {std::string_view("\x01\x04\0", 3), std::string_view("\x01\x04\x02\0", 4), std::string_view("\x01\x04\x02\0\xd9\x80", 6)}) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log request, response;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
        ASSERT_EQ(receive_http3_wire_response(peers, 0, wire, false, response).status_, ruvia::http3_transport_status::accepted);
        // A capacity update alone cannot unblock Required Insert Count 1,
        // even at the boundary between the prefix and the first field.
        ASSERT_EQ(receive_http3_wire(peers.client_, 7, "\x20", false, peers.timestamp_, response).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.client_.close_stream(0, ruvia::http3_error_code::request_cancelled, std::nullopt), ruvia::http3_transport_status::accepted);
        drain_events(peers.client_, response);
        EXPECT_EQ(response.sequence_, "C");
        EXPECT_FALSE(peers.client_.header_block_in_progress());
        ruvia::http3_stream_output out;
        ASSERT_EQ(peers.client_.peek_output(64, out).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(out.stream_id_, 10U);
        ASSERT_EQ(out.byte_size(), 1U);
        EXPECT_EQ(ruvia::as_chars(out.buffers_.front()), "\x40");
    }
}

TEST(Ruvia, http3_exchange_headers_separate_fin_and_close_stream_events) {
    // 1. Client/server header exchange including empty header value and separate-FIN 204.
    {
        http3_peers peers;
        const auto fields = std::to_array<ruvia::http_header_view>({{"X-Empty", ""}, {"x-literal", "one"}, {"X-Another-Field", "two"}});
        auto head = get_request_head;
        head.headers_ = fields;
        http3_event_log req, resp;
        ASSERT_TRUE(peers.send_request(0, head, true, req));
        ASSERT_EQ(req.sequence_, "HE");
        EXPECT_EQ(req.headers_[0].fields_.size(), 5U + fields.size());
        EXPECT_EQ(req.headers_[0].field("x-empty"), "");
        EXPECT_EQ(req.headers_[0].field("x-another-field"), "two");
        EXPECT_TRUE(req.end(0)->trailers_.empty());

        ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
        std::optional<ruvia::http_stream_id> withheld_fin;
        ASSERT_TRUE(relay_http3(peers.server_, peers.client_, resp, peers.timestamp_, nullptr, 64 * 1024, &withheld_fin));
        ASSERT_EQ(withheld_fin, 0U);
        ASSERT_EQ(resp.sequence_, "H");
        EXPECT_EQ(resp.headers_[0].field("server"), "ruvia");
        EXPECT_FALSE(resp.headers_[0].stream_ended_);
        ASSERT_EQ(receive_http3_wire_response(peers, 0, {}, true, resp).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(resp.sequence_, "HE");
        ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.server_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
        EXPECT_FALSE(peers.server_.next_event());
        EXPECT_FALSE(submit_no_content_response(peers.server_, 0).has_value());

        ASSERT_TRUE(peers.send_request(4, {.authority_ = "example.test", .target_ = "/next"}, true, req));
        ruvia::http_response next;
        next.body("next page");
        ASSERT_TRUE(submit_buffered_response(peers.server_, 4, next));
        ASSERT_TRUE(peers.to_client(resp));
        EXPECT_EQ(resp.sequence_, "HEHDE");
        EXPECT_EQ(resp.data(4), "next page");
    }
    // 2. Abnormal close publishes stream_closed with exact wire error code.
    {
        http3_peers peers;
        http3_event_log req, closed;
        ASSERT_TRUE(peers.send_request(4, get_request_head, true, req));
        ASSERT_EQ(peers.server_.close_stream(4, reserved_error, std::nullopt), ruvia::http3_transport_status::accepted);
        drain_events(peers.server_, closed);
        ASSERT_EQ(closed.sequence_, "C");
        EXPECT_EQ(closed.closes_[0].stream_id(), 4U);
        EXPECT_EQ(closed.closes_[0].received_error(), reserved_error);
        EXPECT_EQ(closed.closes_[0].error(), ruvia::http3_error_code::no_error);
        EXPECT_EQ(closed.closes_[0].source(), ruvia::http_stream_close_source::peer);
    }
}

TEST(Ruvia, http3_close_prefers_known_failures_without_reinterpreting_http2_codes) {
    using code = ruvia::http3_error_code;
    constexpr auto unknown = static_cast<code>(0x01);  // HTTP/2 PROTOCOL_ERROR
    struct close_case final {
        code rx_;
        code tx_;
        code received_;
        code effective_;
    };
    for (const auto test : std::array{
             close_case{unknown, code::no_error, unknown, code::no_error},
             close_case{code::no_error, unknown, unknown, code::no_error},
             close_case{unknown, code::message_error, code::message_error, code::message_error},
             close_case{code::request_cancelled, unknown, code::request_cancelled, code::request_cancelled},
             close_case{code::datagram_error, code::qpack_encoder_stream_error, code::datagram_error, code::datagram_error},
         }) {
        http3_peers peers;
        http3_event_log request, log;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, request));
        ASSERT_EQ(peers.server_.shutdown_stream_write(0, test.tx_), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.server_.shutdown_stream_read(0), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.server_.close_stream(0, test.rx_, test.tx_), ruvia::http3_transport_status::accepted);
        drain_events(peers.server_, log);
        ASSERT_EQ(log.sequence_, "TC");
        EXPECT_EQ(log.closes_[0].received_error(), test.received_);
        EXPECT_EQ(log.closes_[0].error(), test.effective_);
        EXPECT_EQ(log.closes_[0].source(), ruvia::http_stream_close_source::peer);
    }
}

TEST(Ruvia, http3_rapid_reset_debt_counts_streams_and_only_refunds_the_second_fin) {
    using status = ruvia::http3_transport_status;
    constexpr auto cancelled = ruvia::http3_error_code::request_cancelled;
    for (const bool response_first : {false, true}) {
        SCOPED_TRACE(response_first);
        http3_peers peers({.settings_ = {.qpack_max_dtable_capacity_ = 0}}, {.settings_ = {.qpack_max_dtable_capacity_ = 0}});
        auto& server = peers.server_;
        server.set_max_client_streams_bidi(ruvia::max_unprocessed_stream_resets + 8);
        http3_event_log requests, responses;
        // A completed exchange at zero debt cannot pay for a later reset.
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, requests));
        ASSERT_TRUE(submit_no_content_response(server, 0).has_value());
        ASSERT_TRUE(peers.to_client(responses));
        ASSERT_EQ(server.close_stream(0, std::nullopt, std::nullopt), status::accepted);

        ASSERT_TRUE(peers.send_request(4, get_request_head, !response_first, requests));
        ASSERT_TRUE(peers.send_request(8, get_request_head, !response_first, requests));
        ASSERT_TRUE(peers.send_request(12, get_request_head, false, requests));
        ASSERT_TRUE(peers.send_request(16, get_request_head, false, requests));
        // Neither a local cancellation nor its peer echo consumes a slot.
        ASSERT_EQ(server.shutdown_stream_read(12), status::accepted);
        ASSERT_EQ(server.shutdown_stream_write(12, cancelled), status::accepted);
        ASSERT_EQ(server.close_stream(12, cancelled, cancelled), status::accepted);
        drain_events(server, requests);
        ASSERT_EQ(requests.closes_.size(), 1U);
        EXPECT_EQ(requests.closes_.front().source(), ruvia::http_stream_close_source::local);

        // STOP_SENDING and RESET_STREAM can both precede the first header.
        // Either order consumes just one slot, even after QUIC retirement.
        const auto reset = [&](ruvia::http_stream_id id) {
            if (response_first) {
                ASSERT_EQ(server.shutdown_stream_read(id, cancelled), status::accepted);
            }
            ASSERT_EQ(server.shutdown_stream_write(id, cancelled), status::accepted);
            if (!response_first) {
                ASSERT_EQ(server.shutdown_stream_read(id, cancelled), status::accepted);
            }
            ASSERT_EQ(server.close_stream(id, cancelled, cancelled), status::accepted);
            drain_events(server);
        };
        // No native stream exists for this reset, reported only at retirement.
        ASSERT_EQ(server.close_stream(20, cancelled, std::nullopt), status::accepted);
        ASSERT_EQ(server.close_stream(20, cancelled, std::nullopt), status::accepted);
        ruvia::http_stream_id next = 24;
        for (std::uint32_t i = 1; i < ruvia::max_unprocessed_stream_resets; ++i, next += 4) {
            ASSERT_NO_FATAL_FAILURE(reset(next));
        }

        ASSERT_TRUE(submit_no_content_response(server, 4).has_value());
        std::vector<http3_withheld_acknowledgement> withheld;
        ASSERT_TRUE(peers.to_client(responses, &withheld));
        ASSERT_TRUE(responses.ended(4));
        if (response_first) {
            ASSERT_FALSE(requests.ended(4));
            ASSERT_EQ(peers.client_.finish_stream(4), ruvia::http_finish_status::accepted);
            ASSERT_TRUE(peers.to_server(requests));
            ASSERT_TRUE(requests.ended(4));
        }
        // The second FIN repays one reset, without waiting for ACK or retirement.
        ASSERT_NO_FATAL_FAILURE(reset(next));
        ASSERT_TRUE(acknowledge_http3(server, withheld));
        ASSERT_EQ(server.close_stream(4, std::nullopt, std::nullopt), status::accepted);

        ASSERT_TRUE(peers.to_client(responses));
        ASSERT_TRUE(submit_no_content_response(server, 8).has_value());
        if (response_first) {
            ASSERT_TRUE(peers.to_client(responses));
            ASSERT_TRUE(responses.ended(8) && !requests.ended(8));
        } else {
            ruvia::http3_stream_output output;
            ASSERT_EQ(server.peek_output(4096, output).status_, status::accepted);
            ASSERT_TRUE(output.stream_id_ == 8 && output.fin_ && output.byte_size() > 1);
            ASSERT_EQ(server.commit_output(8, output.byte_size() - 1), status::accepted);
        }
        // Neither one completed direction nor a partial FIN repays a reset.
        const auto overflow = response_first ? server.shutdown_stream_write(next + 4, cancelled) : server.close_stream(16, cancelled, std::nullopt);
        EXPECT_EQ(overflow, status::protocol_error);
        EXPECT_EQ(server.connection_error(), ruvia::http3_error_code::excessive_load);
        EXPECT_EQ(server.shutdown_stream_read(next + 4, cancelled), status::closed);
        EXPECT_EQ(server.finish_drain(), ruvia::http_submit_status::closed);
    }
}

TEST(Ruvia, http3_received_data_credit_merge_move_and_owned_data_contracts) {
    // 1. Linear credit merge, move, single return, and owned-data scrubbing.
    {
        http3_credit_sink sink;
        http3_peers peers(ruvia::http3_connection::server({}, {.own_data_events_ = true, .received_data_credit_sink_ = &http3_credit_sink::record, .received_data_credit_context_ = &sink}), ruvia::http3_connection::client());
        ASSERT_EQ(peers.client_.submit_request_head(0, {.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming()}), ruvia::http_submit_status::accepted);
        std::vector<ruvia::http_stream_data_event> chunks;
        bool ended = false;
        for (const std::string_view chunk : {"abc", "de"}) {
            ASSERT_EQ(peers.client_.submit_data(0, chunk).consumed_bytes_, chunk.size());
            ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& ev) {
                if (auto* d = ev.data()) {
                    chunks.push_back(std::move(*d));
                } else if (ev.message_end()) {
                    ended = true;
                }
            }));
        }
        EXPECT_FALSE(ended);
        ASSERT_EQ(peers.client_.finish_request(0), ruvia::http_finish_status::accepted);
        ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& ev) {
            ended |= ev.message_end() != nullptr;
        }));
        EXPECT_TRUE(ended);
        std::vector<ruvia::http_received_data_credit> credits;
        std::string body;
        for (auto& c : chunks) {
            body.append(c.text());
            credits.push_back(std::move(c).take_credit());
            EXPECT_FALSE(std::move(c).take_credit().valid());
        }
        EXPECT_EQ(body, "abcde");
        ASSERT_EQ(credits.size(), 2U);
        credits[0].merge(std::move(credits[1]));
        EXPECT_FALSE(credits[1].valid());
        EXPECT_THROW(credits[0].merge(std::move(credits[1])), std::logic_error);
        auto moved = std::move(credits[0]);
        credits.clear();
        EXPECT_TRUE(sink.returned_.empty());
        {
            const auto released = std::move(moved);
        }
        ASSERT_EQ(sink.returned_.size(), 1U);
        EXPECT_EQ(sink.returned_[0], (std::pair<ruvia::http_stream_id, std::size_t>{0, 5}));
    }
    // 2. Peer STOP_SENDING follows all queued owned data; move-assignment returns target credit.
    {
        http3_credit_sink sink;
        http3_peers peers(ruvia::http3_connection::server({}, {.own_data_events_ = true, .received_data_credit_sink_ = &http3_credit_sink::record, .received_data_credit_context_ = &sink}), ruvia::http3_connection::client());
        http3_event_log log;
        ASSERT_TRUE(peers.send_request(0, {.method_ = "POST", .authority_ = "example.test"}, false, log));
        auto wire = wire_data("one") + wire_data("two") + wire_data("three");
        ASSERT_EQ(peers.server_.read_stream(0, ruvia::as_bytes(wire), ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
        std::ranges::fill(wire, 'x');
        auto held = peers.server_.next_event();
        ASSERT_TRUE(held && held->data() && held->data()->text() == "one");
        ASSERT_EQ(peers.server_.shutdown_stream_write(0, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
        auto second = peers.server_.next_event();
        auto third = peers.server_.next_event();
        ASSERT_TRUE(second && second->data() && third && third->data());
        *second->data() = std::move(*third->data());
        EXPECT_EQ(second->data()->text(), "three");
        EXPECT_EQ(sink.total(0), 3U);  // "two" returned on move-assignment
        second.reset();
        third.reset();
        EXPECT_EQ(sink.total(0), 8U);
        const auto stop = peers.server_.next_event();
        ASSERT_TRUE(stop && stop->transport_action() && stop->transport_action()->action() == ruvia::http3_transport_action::stop_sending);
        held.reset();
        EXPECT_EQ(sink.total(0), 11U);
    }
    // 3. Credits of different streams do not merge; escaping credit returns nothing.
    {
        http3_credit_sink sink;
        std::optional<ruvia::http_received_data_credit> c0, c4;
        {
            http3_peers peers(ruvia::http3_connection::server({}, {.received_data_credit_sink_ = &http3_credit_sink::record, .received_data_credit_context_ = &sink}), ruvia::http3_connection::client());
            ASSERT_TRUE(submit_post(peers, 0, "ab") && submit_post(peers, 4, "cde"));
            ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& ev) {
                if (auto* d = ev.data()) {
                    (d->stream_id() == 0 ? c0 : c4).emplace(std::move(*d).take_credit());
                }
            }));
            ASSERT_TRUE(c0 && c4);
            EXPECT_THROW(c0->merge(std::move(*c4)), std::logic_error);
            EXPECT_TRUE(c0->valid() && c4->valid());
            c0.reset();
            EXPECT_EQ(sink.total(0), 2U);
            EXPECT_EQ(sink.total(4), 0U);
        }
        c4.reset();
        EXPECT_EQ(sink.total(4), 0U);
    }
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, http_received_data_credits_of_different_protocols_do_not_merge) {
    auto server = ruvia::http2_connection::server({});
    const auto wire = ruvia::test::http2::opening_wire(1, ruvia::test::http2::request_block("POST", "/upload"), false) + ruvia::test::http2::make_frame(ruvia::http2_frame_type::data, ruvia::test::http2::flag_end_stream, 1, "xy");
    auto h2 = ruvia::test::http2::feed_and_log(server, wire, /*hold_credit=*/true);
    ASSERT_TRUE(h2.log_.held_credit_ && h2.log_.held_credit_->valid());

    http3_peers peers;
    ASSERT_TRUE(submit_post(peers, 0, "ab"));
    std::optional<ruvia::http_received_data_credit> h3;
    ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& ev) {
        if (auto* d = ev.data()) {
            h3.emplace(std::move(*d).take_credit());
        }
    }));
    ASSERT_TRUE(h3 && h3->valid());
    EXPECT_THROW(h3->merge(std::move(*h2.log_.held_credit_)), std::logic_error);
    EXPECT_TRUE(h3->valid() && h2.log_.held_credit_->valid());
}
#endif

TEST(Ruvia, http3_control_bind_settings_limits_and_unbound_drain_checks) {
    auto client = ruvia::http3_connection::client({});
    EXPECT_EQ(client.bind_control_streams(0, 6, 10), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(client.bind_control_streams(2, 7, 10), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(client.bind_control_streams(2, 6, 11), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(client.bind_control_streams(2, 6, 10), ruvia::http3_transport_status::accepted);

    constexpr auto too_large = std::uint64_t{1} << 62;
    EXPECT_THROW((void)ruvia::http3_connection::server({.settings_ = {.max_field_section_size_ = too_large}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http3_connection::server({.settings_ = {.qpack_max_dtable_capacity_ = too_large}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http3_connection::server({.settings_ = {.qpack_blocked_streams_ = too_large}}), std::invalid_argument);

    http3_peers peers({}, {}, http3_peers::control_streams::unbound);
    EXPECT_EQ(peers.client_.begin_drain(), ruvia::http_submit_status::invalid_state);
    EXPECT_EQ(peers.server_.begin_drain(), ruvia::http_submit_status::invalid_state);
    EXPECT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::invalid_state);
    EXPECT_EQ(peers.client_.submit_request_head(0, get_request_head), ruvia::http_submit_status::invalid_state);
    peers.bind();
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    EXPECT_EQ(peers.server_.begin_drain(), ruvia::http_submit_status::accepted);
    EXPECT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
}

TEST(Ruvia, http3_missing_settings_precedes_push_id_and_extension_payload_checks) {
    for (const auto type : {0x03U, 0xf0701U, 0x0cU}) {
        auto receiver = type == 0x0c ? ruvia::http3_connection::client({.settings_ = {.max_field_section_size_ = 1}}) : ruvia::http3_connection::server();
        std::string control(1, '\0');
        append_http3_wire_frame(control, type, std::string_view("\0\x02xy", 4));
        if (type != 0x0c) {
            // The length is complete but the first payload byte has not arrived.
            control.resize(control.size() - 4);
        }
        std::uint64_t timestamp = 1;
        http3_event_log log;
        const auto result = receive_http3_wire(receiver, type == 0x0c ? 3 : 2, control, false, timestamp, log);
        EXPECT_EQ(result.error_code_, ruvia::http3_error_code::missing_settings);
        EXPECT_TRUE(log.origins_.empty());
    }
}

TEST(Ruvia, http3_control_errors_follow_wire_order_across_coalesced_frames) {
    using code = ruvia::http3_error_code;
    for (const bool invalid_id : {false, true}) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log log;
        std::string wire;
        if (invalid_id) {
            // A server GOAWAY must identify a request stream, even when
            // followed by another GOAWAY with an impossible payload width.
            wire = wire_goaway(1);
            append_http3_wire_frame(wire, 0x07, "abc");
        } else {
            // DATA is forbidden on the control stream. The following
            // CANCEL_PUSH would independently reference an ungranted ID.
            append_http3_wire_frame(wire, 0x00, {});
            append_http3_wire_frame(wire, 0x03, std::string_view("\0", 1));
        }
        const auto result = receive_http3_wire(peers.client_, 3, wire, false, peers.timestamp_, log);
        EXPECT_EQ(result.error_code_, invalid_id ? code::id_error : code::frame_unexpected);
        EXPECT_TRUE(log.goaways_.empty());
    }
}

TEST(Ruvia, http3_control_ids_reject_impossible_width_before_payload) {
    for (const bool client : {false, true}) {
        for (const char type : {'\x03', '\x07', '\x0d'}) {
            http3_peers peers;
            ASSERT_TRUE(peers.exchange_settings());
            auto& receiver = client ? peers.client_ : peers.server_;
            const auto stream = client ? 3U : 2U;
            http3_event_log log;
            // Split a two-byte length encoding. No QUIC varint occupies three bytes.
            const std::string header{type, '\x40', '\x03'};
            std::string_view bytes(header);
            const bool forbidden = client && type == '\x0d';
            if (!forbidden) {
                ASSERT_EQ(receive_http3_wire(receiver, stream, bytes.substr(0, 2), false, peers.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
                bytes.remove_prefix(2);
            }
            const auto result = receive_http3_wire(receiver, stream, bytes, false, peers.timestamp_, log);
            EXPECT_EQ(result.error_code_, forbidden ? ruvia::http3_error_code::frame_unexpected : ruvia::http3_error_code::frame_error);
            EXPECT_TRUE(log.goaways_.empty());
            EXPECT_FALSE(receiver.peer_draining());
        }
    }
}

TEST(Ruvia, http3_control_ids_consume_the_entire_payload_before_dispatch) {
    const auto check = [](bool client, unsigned type, std::string_view payload, bool split) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log log;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, log));
        auto& receiver = client ? peers.client_ : peers.server_;
        const auto stream = client ? 3U : 2U;
        std::string wire;
        append_http3_wire_frame(wire, type, payload);
        std::string_view bytes(wire);
        if (split) {
            const auto header = bytes.substr(0, bytes.size() - payload.size());
            ASSERT_EQ(receive_http3_wire(receiver, stream, header, false, peers.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
            // The first ID octet already contradicts the declared length.
            bytes = payload.substr(0, 1);
        }
        const auto result = receive_http3_wire(receiver, stream, bytes, false, peers.timestamp_, log);
        EXPECT_EQ(result.error_code_, client && type == 0x0d ? ruvia::http3_error_code::frame_unexpected : ruvia::http3_error_code::frame_error);
        EXPECT_FALSE(receiver.peer_draining());
        EXPECT_TRUE(log.goaways_.empty() && log.unprocessed_.empty());
    };
    // A server cannot send MAX_PUSH_ID, even with a well-formed ID.
    check(true, 0x0d, "\x01", false);
    // A truncated four-byte ID, or a zero ID followed by what would be
    // an empty extension frame if the declared length were ignored.
    for (const auto payload : {std::string_view("\x80\0", 2), std::string_view("\x40\0\x21\0", 4)}) {
        for (const bool split : {false, true}) {
            check(true, 0x07, payload, split);
            check(false, 0x07, payload, split);
            check(false, 0x0d, payload, split);
        }
    }
    // PRIORITY_UPDATE can have a field value after the ID, but even
    // without one the four-byte ID cannot fit in a two-byte payload.
    check(false, 0xf0700, std::string_view("\x80\0", 2), true);
}

TEST(Ruvia, http3_max_push_id_allows_equal_values_but_not_decreasing_credit) {
    http3_peers peers;
    ASSERT_TRUE(peers.exchange_settings());
    http3_event_log log;
    std::string wire;
    append_http3_wire_frame(wire, 0x0d, "\x40\x40");
    append_http3_wire_frame(wire, 0x0d, std::string_view("\x80\0\0\x40", 4));
    ASSERT_EQ(receive_http3_wire(peers.server_, 2, wire, false, peers.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
    wire.clear();
    append_http3_wire_frame(wire, 0x0d, "\x40\x3f");
    const std::string_view bytes(wire);
    ASSERT_EQ(receive_http3_wire(peers.server_, 2, bytes.substr(0, bytes.size() - 1), false, peers.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
    EXPECT_EQ(receive_http3_wire(peers.server_, 2, bytes.substr(bytes.size() - 1), false, peers.timestamp_, log).error_code_, ruvia::http3_error_code::id_error);
}

TEST(Ruvia, http3_settings_reject_impossible_varint_pairs_before_waiting_for_more_bytes) {
    // A one-byte section, an identifier leaving no value, an oversized
    // value, and a value that would leave a single byte for the next pair.
    for (const auto prefix : {"\x01", "\x02\x40", "\x03\x06\x80", "\x04\x06\x40"}) {
        auto client = ruvia::http3_connection::client();
        http3_event_log log;
        std::uint64_t timestamp = 1;
        const std::string control = std::string("\0\x04", 2) + prefix;
        const auto result = receive_http3_wire(client, 3, control, false, timestamp, log);
        EXPECT_EQ(result.error_code_, ruvia::http3_error_code::frame_error);
        EXPECT_FALSE(client.peer_settings());
    }
}

TEST(Ruvia, http3_settings_reject_reserved_ids_and_invalid_connect_values_in_both_directions) {
    using status = ruvia::http3_transport_status;
    for (const bool server : {false, true}) {
        const auto stream = server ? 2U : 3U;
        for (const char id : {'\0', '\x02', '\x03', '\x04', '\x05', '\x08'}) {
            auto receiver = server ? ruvia::http3_connection::server() : ruvia::http3_connection::client();
            std::string control(1, '\0');
            // An ignored setting with value zero, then a two-byte ID and value.
            append_http3_wire_frame(control, 4, std::string{'\x21', '\0', '\x40', id, '\x40', '\x02'});
            std::uint64_t timestamp = 1;
            http3_event_log log;
            const std::string_view wire = control;
            ASSERT_EQ(receive_http3_wire(receiver, stream, wire.substr(0, wire.size() - 1), false, timestamp, log).status_, status::accepted);
            const auto result = receive_http3_wire(receiver, stream, wire.substr(wire.size() - 1), false, timestamp, log);
            EXPECT_EQ(result.status_, status::protocol_error);
            EXPECT_EQ(result.error_code_, ruvia::http3_error_code::settings_error);
            EXPECT_FALSE(receiver.peer_settings());
        }
        for (const char value : {'\0', '\x01'}) {
            auto receiver = server ? ruvia::http3_connection::server() : ruvia::http3_connection::client();
            std::string control(1, '\0');
            append_http3_wire_frame(control, 4, std::string{'\x21', '\0', '\x08', value, '\x06', '\x02'});
            std::uint64_t timestamp = 1;
            http3_event_log log;
            ASSERT_EQ(receive_http3_wire(receiver, stream, control, false, timestamp, log).status_, status::accepted);
            const auto settings = receiver.peer_settings();
            ASSERT_TRUE(settings);
            EXPECT_EQ(settings->enable_connect_protocol_, !server && value == 1);
            EXPECT_EQ(settings->max_field_section_size_, 2U);
        }
    }
}

TEST(Ruvia, http3_settings_fail_at_the_first_complete_invalid_pair) {
    for (const auto& pair : {std::string("\0\0", 2), std::string("\x06\x01\x06\x02"), std::string("\x08\x02"), std::string("\x33\x02")}) {
        auto server = ruvia::http3_connection::server();
        std::uint64_t timestamp = 1;
        http3_event_log log;
        std::string control(1, '\0');
        append_http3_wire_frame(control, 4, pair + "\x21\x01");
        // Another parameter is still in flight, but cannot repair this pair.
        const auto prefix = std::string_view(control).substr(0, control.size() - 2);
        const auto result = receive_http3_wire(server, 2, prefix, false, timestamp, log);
        EXPECT_EQ(result.error_code_, ruvia::http3_error_code::settings_error);
        EXPECT_FALSE(server.peer_settings());
    }
}

TEST(Ruvia, http3_settings_reject_repeated_known_ids_without_publishing_ambiguous_limits) {
    for (const char id : {'\x01', '\x06', '\x07', '\x08', '\x33'}) {
        auto client = ruvia::http3_connection::client();
        std::string control(1, '\0');
        // Repeat the identifier in a two-byte encoding after an explicit zero.
        append_http3_wire_frame(control, 4, std::string{id, '\0', '\x40', id, '\x01'});
        std::uint64_t timestamp = 1;
        http3_event_log log;
        const std::string_view wire = control;
        ASSERT_EQ(receive_http3_wire(client, 3, wire.substr(0, wire.size() - 2), false, timestamp, log).status_, ruvia::http3_transport_status::accepted);
        EXPECT_EQ(receive_http3_wire(client, 3, wire.substr(wire.size() - 2), false, timestamp, log).error_code_, ruvia::http3_error_code::settings_error);
        EXPECT_FALSE(client.peer_settings());
    }

    // A second frame is a distinct error and cannot supply a limit omitted
    // from the first, even when both arrive in a single read.
    auto client = ruvia::http3_connection::client();
    std::string control(1, '\0');
    append_http3_wire_frame(control, 4, std::string_view("\x21\x06\x21\x01", 4));
    append_http3_wire_frame(control, 4, std::string_view("\x06\x01", 2));
    std::uint64_t timestamp = 1;
    http3_event_log log;
    EXPECT_EQ(receive_http3_wire(client, 3, control, false, timestamp, log).error_code_, ruvia::http3_error_code::frame_unexpected);
    const auto received = client.peer_settings();
    ASSERT_TRUE(received);
    EXPECT_EQ(received->max_field_section_size_, UINT64_MAX);
}

TEST(Ruvia, http3_settings_distinguish_omitted_field_limit_from_maximum_varint) {
    constexpr auto largest = (std::uint64_t{1} << 62) - 1;
    for (const bool present : {false, true}) {
        auto client = ruvia::http3_connection::client();
        std::string settings("\x21\x06", 2);  // Unknown setting with value equal to the limit's ID.
        if (present) {
            settings.append("\x40\x06", 2);
            append_quic_varint(settings, largest);
        }
        std::string control(1, '\0');
        append_http3_wire_frame(control, 4, settings);
        std::uint64_t timestamp = 1;
        http3_event_log log;
        for (const char& byte : control) {
            ASSERT_EQ(receive_http3_wire(client, 3, std::string_view(&byte, 1), false, timestamp, log).status_, ruvia::http3_transport_status::accepted);
        }
        const auto received = client.peer_settings();
        ASSERT_TRUE(received);
        EXPECT_EQ(received->max_field_section_size_, present ? largest : UINT64_MAX);
    }
}

TEST(Ruvia, http3_peer_drain_before_binding_replies_once_and_preserves_drain_history) {
    http3_peers peers({}, {}, http3_peers::control_streams::unbound);
    auto& server = peers.server_;
    ASSERT_EQ(peers.client_.bind_control_streams(2, 6, 10), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.client_.begin_drain(), ruvia::http_submit_status::accepted);
    EXPECT_FALSE(peers.client_.drained());
    http3_event_log inbound, outbound;
    ASSERT_TRUE(peers.to_server(inbound));
    EXPECT_TRUE(peers.client_.drained());
    EXPECT_TRUE(server.peer_draining() && server.drain_final() && !server.local_draining() && !server.drained());
    EXPECT_EQ(server.begin_drain(), ruvia::http_submit_status::invalid_state);
    ASSERT_EQ(server.bind_control_streams(3, 7, 11), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_client(outbound));
    EXPECT_EQ(outbound.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{0}));
    EXPECT_TRUE(server.drained() && !server.local_draining());
    ASSERT_EQ(server.begin_drain(), ruvia::http_submit_status::accepted);
    ASSERT_EQ(server.finish_drain(), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_client(outbound));
    EXPECT_EQ(outbound.goaways_.size(), 1U);
    EXPECT_TRUE(server.local_draining() && server.peer_draining());
    ASSERT_EQ(server.shutdown_stream_read(2, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::protocol_error);
    EXPECT_TRUE(server.local_draining() && server.peer_draining() && server.drain_final() && !server.drained());
    EXPECT_EQ(server.finish_drain(), ruvia::http_submit_status::closed);
    EXPECT_EQ(server.connection_error(), ruvia::http3_error_code::closed_critical_stream);
}

TEST(Ruvia, http3_drain_waits_for_partial_requests_but_not_idle_priority_updates) {
    http3_peers peers;
    ASSERT_TRUE(peers.exchange_settings());
    http3_event_log server, client;
    std::string update;
    append_http3_wire_frame(update, 0xf0700, "\x04u=1");
    ASSERT_EQ(receive_http3_wire(peers.server_, 2, update, false, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
    const auto priority = peers.server_.stream_priority(4);
    ASSERT_TRUE(priority && priority->urgency_.value() == 1);

    // Only the frame type arrived; no begin_headers callback has fired yet.
    const auto request = wire_headers({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}});
    ASSERT_EQ(receive_http3_wire(peers.server_, 0, std::string_view(request).substr(0, 1), false, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
    EXPECT_FALSE(peers.server_.drained());
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.goaways_.size(), 1U);
    EXPECT_FALSE(peers.server_.drained());
    ASSERT_EQ(receive_http3_wire(peers.server_, 0, std::string_view(request).substr(1), true, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(server.ended(0));
    ASSERT_EQ(peers.server_.close_stream(0, std::nullopt, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(peers.server_.drained());
}

TEST(Ruvia, http3_server_and_client_drain_goaway_state_machines) {
    // 1. Server notice then final GOAWAY.
    {
        http3_peers peers;
        http3_event_log req, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, req));
        EXPECT_FALSE(peers.server_.draining() || peers.server_.local_draining() || peers.server_.peer_draining());
        ASSERT_EQ(peers.server_.begin_drain(), ruvia::http_submit_status::accepted);
        EXPECT_TRUE(peers.server_.draining() && peers.server_.local_draining() && !peers.server_.drain_final() && !peers.server_.drained());
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_TRUE(peers.client_.peer_draining() && peers.client_.drain_final() && !peers.client_.drained());
        EXPECT_EQ(client.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{std::nullopt}));
        EXPECT_EQ(peers.client_.submit_request_head(4, get_request_head), ruvia::http_submit_status::closed);

        ASSERT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_EQ(client.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{std::nullopt, 4}));
        ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
        ASSERT_TRUE(peers.to_client(client));
        ASSERT_EQ(peers.server_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
        drain_events(peers.server_);
        ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(peers.server_.drained() && peers.client_.drained());
        EXPECT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
    }
    // 2. Client drain causes server to auto-queue final GOAWAY(4).
    {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        ruvia::http_response resp;
        resp.body("hello");
        ASSERT_TRUE(peers.server_.submit_response_head(0, resp).has_value());
        ASSERT_EQ(peers.server_.submit_data(0, "he").consumed_bytes_, 2U);
        ASSERT_TRUE(peers.to_client(client));

        ASSERT_EQ(peers.client_.begin_drain(), ruvia::http_submit_status::accepted);
        EXPECT_EQ(peers.client_.submit_request_head(4, get_request_head), ruvia::http_submit_status::closed);
        ASSERT_TRUE(peers.to_server(server));
        EXPECT_EQ(server.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{0}));
        EXPECT_TRUE(peers.server_.peer_draining() && peers.server_.drain_final() && !peers.server_.drained());

        ASSERT_TRUE(peers.to_client(client));
        EXPECT_EQ(client.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{4}));
        ASSERT_EQ(peers.server_.submit_data(0, "llo").consumed_bytes_, 3U);
        ASSERT_EQ(peers.server_.finish_stream(0), ruvia::http_finish_status::accepted);
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_EQ(client.sequence_, "HDGDE");
        EXPECT_EQ(client.data(0), "hello");
        ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.server_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
        drain_events(peers.server_);
        EXPECT_TRUE(peers.client_.drained() && peers.server_.drained());
    }
    // 3. Client GOAWAY preserves decreasing push IDs without canceling stream 0.
    {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        server.clear();
        constexpr auto notice = (ruvia::http_stream_id{1} << 62) - 1;
        for (const auto id : {notice, notice - 1, notice - 3, ruvia::http_stream_id{0}}) {
            ASSERT_EQ(receive_http3_wire(peers.server_, 2, wire_goaway(id), false, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
        }
        EXPECT_EQ(server.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{std::nullopt, notice - 1, notice - 3, 0}));
        ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_EQ(client.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{4}));
        EXPECT_TRUE(client.ended(0));
    }
}

TEST(Ruvia, http3_server_drain_preserves_the_last_accepted_request) {
    constexpr auto last = (ruvia::http_stream_id{1} << 62) - 4;
    for (const bool peer_initiated : {false, true}) {
        http3_peers peers;
        peers.server_.set_max_client_streams_bidi(ruvia::http_stream_id{1} << 60);
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(last, get_request_head, true, server));
        ASSERT_TRUE(server.ended(last));
        if (peer_initiated) {
            ASSERT_EQ(peers.client_.begin_drain(), ruvia::http_submit_status::accepted);
            ASSERT_TRUE(peers.to_server(server));
        } else {
            ASSERT_EQ(peers.server_.begin_drain(), ruvia::http_submit_status::accepted);
            ASSERT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
        }
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_TRUE(client.goaways_.empty());
        EXPECT_TRUE(client.unprocessed_.empty());
        ASSERT_TRUE(submit_no_content_response(peers.server_, last).has_value());
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_TRUE(client.ended(last));
        ASSERT_EQ(peers.server_.close_stream(last, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(peers.server_.drained());
    }
}

TEST(Ruvia, http3_server_goaway_rejects_the_last_request_with_partial_headers) {
    constexpr auto last = (ruvia::http_stream_id{1} << 62) - 4;
    http3_peers peers;
    ASSERT_TRUE(peers.exchange_settings());
    peers.server_.set_max_client_streams_bidi(ruvia::http_stream_id{1} << 60);
    http3_event_log server;
    const auto wire = wire_headers({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}});
    const auto split = wire.size() - 1;
    ASSERT_EQ(receive_http3_wire(peers.server_, last, std::string_view(wire).substr(0, split), false, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.begin_drain(), ruvia::http_submit_status::accepted);
    ASSERT_EQ(receive_http3_wire(peers.server_, last, std::string_view(wire).substr(split), true, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(server.headers_.empty());
    EXPECT_FALSE(server.ended(last));
    EXPECT_TRUE(has_local_action(server, last, ruvia::http3_error_code::request_rejected, ruvia::http3_transport_action::reset_stream));
}

TEST(Ruvia, http3_client_reports_requests_beyond_goaway_and_decreasing_cutoffs_as_unprocessed) {
    // 1. 40 queued requests + max-varint notice boundary.
    {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
        ASSERT_TRUE(peers.to_client(client));
        ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));

        constexpr auto notice = (ruvia::http_stream_id{1} << 62) - 4;
        std::vector<ruvia::http_stream_id> queued;
        std::string expected_seq = "G";
        for (std::size_t i = 0; i < 40; ++i) {
            const auto sid = 8U + 4U * static_cast<ruvia::http_stream_id>(i);
            ASSERT_EQ(peers.client_.submit_request_head(sid, get_request_head), ruvia::http_submit_status::accepted);
            queued.push_back(sid);
            expected_seq.append("UTT");
        }
        ASSERT_EQ(peers.client_.submit_request_head(notice, get_request_head), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.server_.begin_drain(), ruvia::http_submit_status::accepted);
        client.clear();
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_EQ(client.sequence_, "GUTT");
        EXPECT_EQ(client.unprocessed_, (std::vector<ruvia::http_stream_id>{notice}));

        ASSERT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
        client.clear();
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_EQ(client.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{8}));
        EXPECT_EQ(client.unprocessed_, queued);
        EXPECT_EQ(client.sequence_, expected_seq);
        for (const auto sid : queued) {
            EXPECT_TRUE(has_local_reset_pair(client, sid, ruvia::http3_error_code::request_cancelled));
        }

        ASSERT_TRUE(submit_no_content_response(peers.server_, 4).has_value());
        client.clear();
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_TRUE(client.ended(4) && client.unprocessed_.empty());
        ASSERT_EQ(peers.client_.close_stream(notice, std::nullopt, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
        for (const auto sid : queued) {
            ASSERT_EQ(peers.client_.close_stream(sid, std::nullopt, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
        }
        ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.client_.close_stream(4, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
        client.clear();
        drain_events(peers.client_, client);
        EXPECT_TRUE(client.closes_.empty() && peers.client_.drained());
    }
    // 2. Decreasing peer GOAWAY (16, 8, 4) keeps stream 0 open and cancels 8 & 4.
    {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        ASSERT_EQ(peers.client_.submit_request_head(4, get_request_head), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.client_.submit_request_head(8, get_request_head), ruvia::http_submit_status::accepted);
        ruvia::http_response resp;
        resp.body("hello");
        ASSERT_TRUE(peers.server_.submit_response_head(0, resp).has_value());
        ASSERT_EQ(peers.server_.submit_data(0, "he").consumed_bytes_, 2U);
        ASSERT_TRUE(peers.to_client(client));

        for (const auto cutoff : {16U, 8U, 4U}) {
            ASSERT_EQ(receive_http3_wire(peers.client_, 3, wire_goaway(cutoff), false, peers.timestamp_, client).status_, ruvia::http3_transport_status::accepted);
            EXPECT_EQ(peers.client_.submit_request_head(12, get_request_head), ruvia::http_submit_status::closed);
        }
        EXPECT_EQ(client.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{16, 8, 4}));
        EXPECT_EQ(client.unprocessed_, (std::vector<ruvia::http_stream_id>{8, 4}));
        for (const auto id : {8U, 4U}) {
            EXPECT_TRUE(has_local_reset_pair(client, id, ruvia::http3_error_code::request_cancelled));
            ASSERT_EQ(peers.client_.close_stream(id, std::nullopt, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
        }
        ASSERT_EQ(peers.server_.submit_data(0, "llo").consumed_bytes_, 3U);
        ASSERT_EQ(peers.server_.finish_stream(0), ruvia::http_finish_status::accepted);
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_EQ(client.data(0), "hello");
        EXPECT_TRUE(client.ended(0) && client.closes_.empty());
        ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(peers.client_.drained());
    }
    // 3. GOAWAY after client request FIN cancels only receive half (STOP_SENDING).
    {
        http3_peers peers({.settings_ = {.qpack_max_dtable_capacity_ = 0}});
        ASSERT_TRUE(peers.exchange_settings());
        ASSERT_EQ(peers.client_.submit_request_head(0, get_request_head), ruvia::http_submit_status::accepted);
        ruvia::http3_stream_output out;
        ASSERT_EQ(peers.client_.peek_output(1024, out).status_, ruvia::http3_transport_status::accepted);
        ASSERT_TRUE(out.stream_id_ == 0U && out.fin_);
        const auto bytes = out.byte_size();
        ASSERT_EQ(peers.client_.commit_output(0, bytes), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.client_.acknowledge_output(0, bytes), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
        http3_event_log client;
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_EQ(client.sequence_, "GUT");
        EXPECT_TRUE(has_local_cancel(client, 0, ruvia::http3_transport_action::stop_sending));
        EXPECT_EQ(peers.client_.close_stream(0, ruvia::http3_error_code::request_cancelled, std::nullopt), ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(peers.client_.drained());
    }
}

TEST(Ruvia, http3_goaway_cannot_retry_a_partial_or_qpack_blocked_response) {
    constexpr std::string_view wire("\x01\x04\x02\0\xd9\x80", 6);
    for (const auto count : {1U, 2U, 3U, 6U}) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log request, response;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
        ASSERT_EQ(receive_http3_wire_response(peers, 0, wire.substr(0, count), count == wire.size(), response).status_, ruvia::http3_transport_status::accepted);
        ASSERT_TRUE(response.headers_.empty());
        const auto result = receive_http3_wire(peers.client_, 3, wire_goaway(0), false, peers.timestamp_, response);
        EXPECT_EQ(result.error_code_, ruvia::http3_error_code::id_error);
        EXPECT_TRUE(response.goaways_.empty() && response.unprocessed_.empty());
    }
}

TEST(Ruvia, http3_split_response_frame_type_prevents_retry_after_rejection_and_retirement) {
    using code = ruvia::http3_error_code;
    constexpr auto accepted = ruvia::http3_transport_status::accepted;
    http3_peers peers;
    ASSERT_TRUE(peers.exchange_settings());
    http3_event_log request, response;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
    // Two-byte HEADERS type followed by the first octet of a two-byte length.
    ASSERT_EQ(receive_http3_wire_response(peers, 0, "\x40", false, response).status_, accepted);
    ASSERT_EQ(receive_http3_wire_response(peers, 0, "\x01\x40", false, response).status_, accepted);
    ASSERT_EQ(peers.client_.shutdown_stream_read(0, code::request_rejected), accepted);
    drain_events(peers.client_, response);
    ASSERT_EQ(response.sequence_, "T");
    EXPECT_EQ(response.transport_actions_.front().origin(), ruvia::http3_transport_action_origin::peer);
    ASSERT_EQ(peers.client_.close_stream(0, code::request_rejected, std::nullopt), accepted);
    drain_events(peers.client_, response);
    EXPECT_EQ(response.sequence_, "TC");
    EXPECT_EQ(receive_http3_wire(peers.client_, 3, wire_goaway(0), false, peers.timestamp_, response).error_code_, code::id_error);
    EXPECT_TRUE(response.goaways_.empty() && response.unprocessed_.empty());
}

TEST(Ruvia, http3_goaway_cannot_exclude_headers_crossing_stop_sending) {
    constexpr auto accepted = ruvia::http3_transport_status::accepted;
    for (const bool split : {false, true}) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));
        if (split) {
            ASSERT_EQ(receive_http3_wire_response(peers, 4, "\x40", false, client).status_, accepted);
        }
        ASSERT_EQ(peers.client_.shutdown_stream_read(4), accepted);
        const auto wire = split ? std::string("\x01") : wire_headers({{":status", "200"}});
        ASSERT_EQ(receive_http3_wire_response(peers, 4, wire, false, client).status_, accepted);
        EXPECT_TRUE(client.headers_.empty());
        EXPECT_FALSE(peers.client_.header_block_in_progress());
        const auto result = receive_http3_wire(peers.client_, 3, wire_goaway(0), false, peers.timestamp_, client);
        EXPECT_EQ(result.error_code_, ruvia::http3_error_code::id_error);
        EXPECT_TRUE(client.goaways_.empty() && client.unprocessed_.empty());
    }
}

TEST(Ruvia, http3_goaway_cannot_exclude_an_interim_response) {
    http3_peers peers;
    http3_event_log server, client;
    ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));
    ASSERT_TRUE(peers.server_.submit_interim_response_head(4, ruvia::http_interim_response_head(ruvia::http_status::early_hints)));
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.headers_.size(), 1U);
    ASSERT_EQ(client.headers_.front().status_, ruvia::http_received_status{103});
    ASSERT_EQ(peers.client_.submit_request_head(8, get_request_head), ruvia::http_submit_status::accepted);
    const auto result = receive_http3_wire(peers.client_, 3, wire_goaway(4), false, peers.timestamp_, client);
    EXPECT_EQ(result.error_code_, ruvia::http3_error_code::id_error);
    EXPECT_TRUE(client.goaways_.empty() && client.unprocessed_.empty());
}

TEST(Ruvia, http3_goaway_cannot_exclude_a_final_response_even_after_stream_retirement) {
    for (const bool retired : {false, true}) {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));
        for (const auto id : {4U, 0U}) {
            ASSERT_TRUE(submit_no_content_response(peers.server_, id));
            ASSERT_TRUE(peers.to_client(client));
            ASSERT_TRUE(client.ended(id));
            if (retired) {
                ASSERT_EQ(peers.client_.close_stream(id, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
            }
        }
        ASSERT_EQ(peers.client_.submit_request_head(8, get_request_head), ruvia::http_submit_status::accepted);
        client.clear();
        const auto result = receive_http3_wire(peers.client_, 3, wire_goaway(4), false, peers.timestamp_, client);
        EXPECT_EQ(result.status_, ruvia::http3_transport_status::protocol_error);
        EXPECT_EQ(result.error_code_, ruvia::http3_error_code::id_error);
        EXPECT_TRUE(client.goaways_.empty() && client.unprocessed_.empty());
    }
}

TEST(Ruvia, http3_goaway_and_transport_retirement_preserve_a_malformed_response_error) {
    using code = ruvia::http3_error_code;
    constexpr auto accepted = ruvia::http3_transport_status::accepted;
    for (const auto error : {code::no_error, reserved_error}) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));
        const auto malformed = wire_headers({{":status", "200"}, {"te", "trailers"}});
        ASSERT_EQ(receive_http3_wire_response(peers, 0, malformed, true, client).status_, accepted);
        ASSERT_TRUE(has_local_message_error(client, 0, true));
        client.clear();
        ASSERT_EQ(receive_http3_wire(peers.client_, 3, wire_goaway(4), false, peers.timestamp_, client).status_, accepted);
        EXPECT_EQ(client.unprocessed_, (std::vector<ruvia::http_stream_id>{4}));
        ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, error), accepted);
        drain_events(peers.client_, client);
        ASSERT_EQ(client.closes_.size(), 1U);
        EXPECT_EQ(client.closes_.front().stream_id(), 0U);
        EXPECT_EQ(client.closes_.front().source(), ruvia::http_stream_close_source::local);
        EXPECT_EQ(client.closes_.front().error(), code::message_error);
        client.clear();
        EXPECT_EQ(receive_http3_wire(peers.client_, 3, wire_goaway(0), false, peers.timestamp_, client).error_code_, code::id_error);
        EXPECT_TRUE(client.goaways_.empty() && client.unprocessed_.empty());
    }
}

TEST(Ruvia, http3_malformed_response_after_stop_sending_only_aborts_the_read_half) {
    using code = ruvia::http3_error_code;
    constexpr auto accepted = ruvia::http3_transport_status::accepted;
    http3_peers peers;
    http3_event_log server, client;
    ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
    ASSERT_EQ(peers.client_.shutdown_stream_write(0, code::no_error), accepted);
    drain_events(peers.client_, client);
    ASSERT_EQ(client.sequence_, "T");
    client.clear();

    const auto malformed = wire_headers({{":status", "200"}, {"te", "trailers"}});
    ASSERT_EQ(receive_http3_wire_response(peers, 0, malformed, false, client).status_, accepted);
    EXPECT_EQ(client.sequence_, "T");
    EXPECT_TRUE(has_local_action(client, 0, code::message_error, ruvia::http3_transport_action::stop_sending));
    ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, code::no_error), accepted);
    drain_events(peers.client_, client);
    ASSERT_EQ(client.closes_.size(), 1U);
    EXPECT_EQ(client.closes_.front().error(), code::message_error);
    EXPECT_FALSE(peers.client_.connection_error());
}

TEST(Ruvia, http3_duplicate_shutdown_does_not_reclassify_a_cancelled_request) {
    using code = ruvia::http3_error_code;
    constexpr auto accepted = ruvia::http3_transport_status::accepted;
    for (const bool reset_first : {true, false}) {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
        auto& connection = peers.client_;
        for (const bool reset : {reset_first, !reset_first}) {
            const auto shutdown = [&](code error) {
                return reset ? connection.shutdown_stream_read(0, error) : connection.shutdown_stream_write(0, error);
            };
            ASSERT_EQ(shutdown(code::request_cancelled), accepted);
            ASSERT_EQ(shutdown(code::request_cancelled), accepted);
            ASSERT_EQ(shutdown(code::request_rejected), accepted);
            client.clear();
            drain_events(connection, client);
            ASSERT_EQ(client.sequence_, "T");
            EXPECT_EQ(client.transport_actions_.front().action(), reset ? ruvia::http3_transport_action::reset_stream : ruvia::http3_transport_action::stop_sending);
            EXPECT_EQ(client.transport_actions_.front().received_error(), code::request_cancelled);
        }
        ASSERT_EQ(connection.close_stream(0, code::request_rejected, code::request_cancelled), accepted);
        client.clear();
        drain_events(connection, client);
        EXPECT_EQ(client.sequence_, "C");
    }
}

TEST(Ruvia, http3_abandoned_response_cannot_become_retryable_on_the_other_half_or_goaway) {
    using code = ruvia::http3_error_code;
    constexpr auto accepted = ruvia::http3_transport_status::accepted;
    for (const bool goaway : {false, true}) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
        auto& connection = peers.client_;
        ASSERT_EQ(connection.shutdown_stream_read(0), accepted);
        if (goaway) {
            ASSERT_EQ(receive_http3_wire(connection, 3, wire_goaway(0), false, peers.timestamp_, client).status_, accepted);
            EXPECT_EQ(client.sequence_, "G");
        } else {
            ASSERT_EQ(connection.shutdown_stream_write(0, code::request_rejected), accepted);
            drain_events(connection, client);
            ASSERT_EQ(client.sequence_, "T");
            EXPECT_EQ(client.transport_actions_.front().action(), ruvia::http3_transport_action::stop_sending);
        }
        client.clear();
        ASSERT_EQ(connection.close_stream(0, code::request_cancelled, std::nullopt), accepted);
        drain_events(connection, client);
        ASSERT_EQ(client.sequence_, "C");
        EXPECT_EQ(client.closes_.front().error(), code::request_cancelled);
        EXPECT_EQ(client.closes_.front().source(), ruvia::http_stream_close_source::local);
    }
}

TEST(Ruvia, http3_datagram_before_response_headers_precludes_request_replay) {
    using code = ruvia::http3_error_code;
    constexpr auto accepted = ruvia::http3_transport_status::accepted;
    http3_peers peers({.settings_ = {.enable_h3_datagram_ = true}, .enable_connect_protocol_ = true}, {.settings_ = {.enable_h3_datagram_ = true}});
    ASSERT_TRUE(peers.exchange_settings());
    constexpr std::array headers{ruvia::http_header_view{"capsule-protocol", "?1"}};
    ASSERT_TRUE(peers.deliver_request_head(0, {.method_ = "CONNECT", .protocol_ = "example", .authority_ = "example.test", .headers_ = headers}));
    constexpr std::array<std::byte, 1> datagram{};
    ASSERT_EQ(peers.client_.read_datagram(datagram).status_, accepted);
    auto event = peers.client_.next_event();
    ASSERT_TRUE(event && event->datagram());

    http3_event_log client;
    ASSERT_EQ(peers.client_.shutdown_stream_read(0, code::request_rejected), accepted);
    drain_events(peers.client_, client);
    EXPECT_EQ(client.sequence_, "T");
    ASSERT_EQ(peers.client_.close_stream(0, code::request_rejected, std::nullopt), accepted);
    drain_events(peers.client_, client);
    EXPECT_EQ(client.sequence_, "TC");
    EXPECT_EQ(receive_http3_wire(peers.client_, 3, wire_goaway(0), false, peers.timestamp_, client).error_code_, code::id_error);
    EXPECT_TRUE(client.goaways_.empty() && client.unprocessed_.empty());
}

TEST(Ruvia, http3_request_rejected_retryability_depends_on_response_head) {
    {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        ASSERT_EQ(peers.client_.close_stream(0, ruvia::http3_error_code::request_rejected, std::nullopt), ruvia::http3_transport_status::accepted);
        drain_events(peers.client_, client);
        EXPECT_EQ(client.sequence_, "U");
        EXPECT_EQ(client.unprocessed_, (std::vector<ruvia::http_stream_id>{0}));
    }
    // 1. After 103 Early Hints, REQUEST_REJECTED is not retryable.
    {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
        ASSERT_TRUE(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints)).has_value());
        ASSERT_TRUE(peers.to_client(client));
        ASSERT_EQ(client.headers_.front().status_->value(), 103U);
        ASSERT_EQ(peers.client_.shutdown_stream_read(0, ruvia::http3_error_code::request_rejected), ruvia::http3_transport_status::accepted);
        drain_events(peers.client_, client);
        EXPECT_TRUE(client.unprocessed_.empty());
        ASSERT_EQ(client.transport_actions_.size(), 1U);
        EXPECT_EQ(client.transport_actions_[0].error(), ruvia::http3_error_code::request_rejected);
        ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
        ASSERT_TRUE(peers.to_server(server));
        EXPECT_TRUE(server.ended(0));
    }
    // 2. Before any response head, both RESET_STREAM and STOP_SENDING mark unprocessed; after 200 they do not.
    for (const bool peer_reset : {true, false}) {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
        const auto term = [&](ruvia::http_stream_id id) {
            return peer_reset ? peers.client_.shutdown_stream_read(id, ruvia::http3_error_code::request_rejected) : peers.client_.shutdown_stream_write(id, ruvia::http3_error_code::request_rejected);
        };
        ASSERT_EQ(term(0), ruvia::http3_transport_status::accepted);
        drain_events(peers.client_, client);
        EXPECT_EQ(client.sequence_, "UT");
        EXPECT_EQ(client.unprocessed_, (std::vector<ruvia::http_stream_id>{0}));
        EXPECT_TRUE(has_local_cancel(client, 0, peer_reset ? ruvia::http3_transport_action::reset_stream : ruvia::http3_transport_action::stop_sending));
        ASSERT_EQ(peers.client_.close_stream(0, ruvia::http3_error_code::request_rejected, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
        EXPECT_FALSE(peers.client_.next_event());

        ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));
        ASSERT_TRUE(peers.server_.submit_streaming_response_head(4, ruvia::http_response{}).has_value());
        client.clear();
        ASSERT_TRUE(peers.to_client(client));
        ASSERT_EQ(term(4), ruvia::http3_transport_status::accepted);
        client.clear();
        drain_events(peers.client_, client);
        EXPECT_TRUE(client.unprocessed_.empty());
        ASSERT_EQ(client.transport_actions_.size(), 1U);
        EXPECT_EQ(client.transport_actions_[0].origin(), ruvia::http3_transport_action_origin::peer);
    }
}

TEST(Ruvia, http3_frame_and_field_observers_report_received_wire_order) {
    http3_observation obs;
    http3_peers peers({.observers_ = {.frame_observer_ = &http3_observation::frame, .field_observer_ = &http3_observation::field, .context_ = &obs}});
    ASSERT_EQ(peers.client_.submit_request_head(0, {.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming()}), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_data(0, "abc").status_, ruvia::http_data_submit_status::complete);
    constexpr std::array trailers{ruvia::http_header_view{"x-checksum", "c2f1"}};
    ASSERT_EQ(peers.client_.finish_request(0, trailers), ruvia::http_finish_status::accepted);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_TRUE(server.ended(0));

    for (std::size_t i = 0; i < obs.frames_.size(); ++i) {
        EXPECT_EQ(obs.frames_[i].observation_sequence_, i);
    }
    const auto ctrl = std::ranges::find_if(obs.frames_, [](const auto& f) {
        return f.stream_id_ == 2;
    });
    ASSERT_NE(ctrl, obs.frames_.end());
    EXPECT_EQ(ctrl->type_, ruvia::http3_frame_type::settings);
    std::vector<ruvia::http3_frame_metadata> req;
    std::ranges::copy_if(obs.frames_, std::back_inserter(req), [](const auto& f) {
        return f.stream_id_ == 0;
    });
    ASSERT_EQ(req.size(), 3U);
    EXPECT_EQ(req[0].type_, ruvia::http3_frame_type::headers);
    EXPECT_EQ(req[1].type_, ruvia::http3_frame_type::data);
    EXPECT_EQ(req[1].payload_length_, 3U);
    EXPECT_EQ(req[2].type_, ruvia::http3_frame_type::headers);
    EXPECT_TRUE(std::ranges::none_of(obs.frames_, [](const auto& f) {
        return f.stream_id_ == 6 || f.stream_id_ == 10;
    }));

    using phase = ruvia::http_field_observation_phase;
    using sec = ruvia::http_field_section;
    const auto hdr_end = std::ranges::find_if(obs.fields_, [](const auto& r) {
        return r.phase_ == phase::end;
    });
    ASSERT_NE(hdr_end, obs.fields_.end());
    EXPECT_EQ(obs.fields_.front().phase_, phase::begin);
    EXPECT_TRUE(std::ranges::any_of(obs.fields_.begin() + 1, hdr_end, [](const auto& r) {
        return r.name_ == ":method" && r.value_ == "POST";
    }));
    ASSERT_EQ(obs.fields_.end() - hdr_end, 4);
    EXPECT_EQ(hdr_end[1].section_, sec::trailer);
    EXPECT_EQ(hdr_end[2].name_, "x-checksum");
    EXPECT_EQ(hdr_end[2].value_, "c2f1");
    EXPECT_EQ(hdr_end[3].phase_, phase::end);
}

TEST(Ruvia, http3_datagrams_wait_for_local_settings_commit_not_control_stream_flush) {
    http3_peers peers({.settings_ = {.enable_h3_datagram_ = true}, .enable_connect_protocol_ = true}, {.settings_ = {.enable_h3_datagram_ = true}});
    http3_event_log log;
    ASSERT_TRUE(peers.to_client(log));
    ASSERT_EQ(peers.client_.submit_request_head(0, {.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "proxy.test", .target_ = "/.well-known/masque/udp/echo.test/53/"}), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_priority_update(0, {.urgency_ = 1}), ruvia::http_submit_status::accepted);
    EXPECT_FALSE(peers.client_.datagram_prefix(0));
    ruvia::http3_stream_output out;
    for (unsigned i = 0; !peers.server_.peer_settings() && i < 128; ++i) {
        ASSERT_EQ(peers.client_.peek_output(1, out).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.client_.peek_output(1, out).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(out.byte_size(), 1U);
        EXPECT_FALSE(peers.client_.datagram_prefix(0));
        ASSERT_EQ(peers.client_.commit_output(out.stream_id_, 1), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.server_.read_stream(out.stream_id_, out.buffers_[0], ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.client_.acknowledge_output(out.stream_id_, 1), ruvia::http3_transport_status::accepted);
    }
    ASSERT_TRUE(peers.server_.peer_settings());
    EXPECT_TRUE(peers.client_.datagram_prefix(0));
    EXPECT_FALSE(peers.client_.output_flushed(2));
}

TEST(Ruvia, http3_datagrams_negotiation_ownership_and_errors) {
    constexpr ruvia::http_request_head_view udp{.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "proxy.test", .target_ = "/.well-known/masque/udp/echo.test/53/"};
    // 1. Negotiated, stream-scoped, zero-copy borrowed read + events_pending + close drops.
    {
        http3_peers peers({.settings_ = {.max_field_section_size_ = 8192, .qpack_max_dtable_capacity_ = 256, .qpack_blocked_streams_ = 3, .enable_h3_datagram_ = true}, .enable_connect_protocol_ = true}, {.settings_ = {.enable_h3_datagram_ = true}});
        const auto advertised = peers.server_.local_settings();
        EXPECT_FALSE(peers.client_.peer_settings());
        ASSERT_TRUE(peers.exchange_settings());
        const auto received = peers.client_.peer_settings();
        ASSERT_TRUE(received && received->enable_connect_protocol_ && received->h3_datagram_);
        EXPECT_EQ(*received, advertised);
        EXPECT_EQ(peers.server_.peer_settings(), peers.client_.local_settings());
        EXPECT_FALSE(peers.client_.datagram_prefix(0));
        ASSERT_TRUE(peers.deliver_request_head(0, udp));
        const auto prefix = peers.client_.datagram_prefix(0);
        ASSERT_TRUE(prefix && prefix->size_ == 1 && prefix->bytes_[0] == std::byte{0});
        const std::string wire("\0\0echo", 6);
        ASSERT_EQ(peers.server_.read_datagram(ruvia::as_bytes(wire)).status_, ruvia::http3_transport_status::accepted);
        EXPECT_EQ(peers.server_.read_datagram(ruvia::as_bytes(wire)).status_, ruvia::http3_transport_status::events_pending);
        auto ev = peers.server_.next_event();
        ASSERT_TRUE(ev && ev->datagram());
        EXPECT_EQ(ev->datagram()->bytes().data(), ruvia::as_bytes(wire).data() + 1);
        EXPECT_EQ(std::move(*ev->datagram()).take_text(), std::string_view("\0echo", 5));
        EXPECT_TRUE(ev->datagram()->bytes().empty());
        const std::string unknown("\1\0echo", 6);
        EXPECT_EQ(peers.server_.read_datagram(ruvia::as_bytes(unknown)).status_, ruvia::http3_transport_status::accepted);
        EXPECT_FALSE(peers.server_.next_event());
        ASSERT_EQ(peers.server_.close_stream(0, ruvia::http3_error_code::request_cancelled, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
        drain_events(peers.server_);
        EXPECT_FALSE(peers.server_.datagram_prefix(0));
        EXPECT_EQ(peers.server_.read_datagram(ruvia::as_bytes(wire)).status_, ruvia::http3_transport_status::accepted);
        EXPECT_FALSE(peers.server_.next_event());
    }
    // 2. Owned datagrams survive input overwrite and transfer binary payloads.
    {
        http3_peers peers(ruvia::http3_connection::server({.settings_ = {.enable_h3_datagram_ = true}, .enable_connect_protocol_ = true}, {.own_data_events_ = true}), ruvia::http3_connection::client({.settings_ = {.enable_h3_datagram_ = true}}));
        ASSERT_TRUE(peers.exchange_settings());
        ASSERT_TRUE(peers.deliver_request_head(0, udp));
        for (const auto size : {0U, 8U, 1024U}) {
            std::string payload(size, '\xff');
            if (!payload.empty()) {
                payload.front() = '\0';
            }
            auto wire = std::string(1, '\0') + payload;
            ASSERT_EQ(peers.server_.read_datagram(ruvia::as_bytes(wire)).status_, ruvia::http3_transport_status::accepted);
            std::ranges::fill(wire, '\0');
            auto first = peers.server_.next_event();
            ASSERT_EQ(peers.server_.read_datagram(ruvia::as_bytes(wire)).status_, ruvia::http3_transport_status::accepted);
            auto second = peers.server_.next_event();
            const auto bytes = ruvia::as_bytes(payload);
            EXPECT_EQ(std::move(*first->datagram()).take_bytes(), std::vector<std::byte>(bytes.begin(), bytes.end()));
            EXPECT_EQ(std::move(*second->datagram()).take_text(), std::string(size, '\0'));
        }
    }
    // 3. Truncated prefix and disabled setting are connection errors.
    auto enabled = ruvia::http3_connection::server({.settings_ = {.enable_h3_datagram_ = true}});
    const auto trunc = enabled.read_datagram(ruvia::as_bytes("\x40"));
    EXPECT_EQ(trunc.status_, ruvia::http3_transport_status::protocol_error);
    EXPECT_EQ(trunc.error_code_, ruvia::http3_error_code::datagram_error);
    auto bounded = ruvia::http3_connection::server({.settings_ = {.enable_h3_datagram_ = true}});
    bounded.set_max_client_streams_bidi(std::uint64_t{1} << 60);
    std::string quarter;
    append_quic_varint(quarter, (std::uint64_t{1} << 60) - 1);
    EXPECT_EQ(bounded.read_datagram(ruvia::as_bytes(quarter)).status_, ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(bounded.next_event());
    quarter.clear();
    append_quic_varint(quarter, std::uint64_t{1} << 60);
    EXPECT_EQ(bounded.read_datagram(ruvia::as_bytes(quarter)).error_code_, ruvia::http3_error_code::datagram_error);
    auto disabled = ruvia::http3_connection::server();
    const std::string wire("\0hello", 6);
    EXPECT_EQ(disabled.read_datagram(ruvia::as_bytes(wire)).status_, ruvia::http3_transport_status::protocol_error);
}

TEST(Ruvia, http3_datagram_sender_must_also_enable_datagrams) {
    http3_peers peers({.settings_ = {.enable_h3_datagram_ = true}, .enable_connect_protocol_ = true}, {.settings_ = {.enable_h3_datagram_ = false}});
    ASSERT_TRUE(peers.exchange_settings());
    ASSERT_TRUE(peers.deliver_request_head(0, {.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "proxy.test", .target_ = "/.well-known/masque/udp/echo.test/53/"}));
    constexpr std::array<std::byte, 1> datagram{};
    const auto result = peers.server_.read_datagram(datagram);
    EXPECT_EQ(result.status_, ruvia::http3_transport_status::protocol_error);
    EXPECT_EQ(result.error_code_, ruvia::http3_error_code::datagram_error);
    EXPECT_FALSE(peers.server_.next_event());
}

TEST(Ruvia, http3_datagram_overtaking_settings_still_requires_sender_opt_in) {
    const auto request = wire_headers({{":method", "CONNECT"}, {":protocol", "connect-udp"}, {":scheme", "https"}, {":authority", "proxy.test"}, {":path", "/udp"}});
    for (const auto settings : {std::string_view{}, std::string_view("\x33\0", 2), std::string_view("\x33\x01", 2)}) {
        http3_peers peers({.settings_ = {.enable_h3_datagram_ = true}, .enable_connect_protocol_ = true});
        http3_event_log log;
        ASSERT_TRUE(peers.to_client(log));
        ASSERT_EQ(receive_http3_wire(peers.server_, 0, request, false, peers.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
        ASSERT_FALSE(peers.server_.peer_settings());
        constexpr std::array<std::byte, 1> datagram{};
        ASSERT_EQ(peers.server_.read_datagram(datagram).status_, ruvia::http3_transport_status::accepted);
        drain_events(peers.server_, log);
        ASSERT_EQ(log.datagrams_.size(), 1U);

        std::string control(1, '\0');
        append_http3_wire_frame(control, 4, settings);
        const auto result = receive_http3_wire(peers.server_, 2, control, false, peers.timestamp_, log);
        if (settings == "\x33\x01") {
            EXPECT_EQ(result.status_, ruvia::http3_transport_status::accepted);
            ASSERT_TRUE(peers.server_.peer_settings());
            EXPECT_TRUE(peers.server_.peer_settings()->h3_datagram_);
        } else {
            EXPECT_EQ(result.error_code_, ruvia::http3_error_code::datagram_error);
            EXPECT_FALSE(peers.server_.peer_settings());
        }
    }
}

TEST(Ruvia, http3_datagrams_distinguish_unopened_from_unavailable_request_streams) {
    auto server = ruvia::http3_connection::server({.settings_ = {.max_concurrent_streams_ = 2, .enable_h3_datagram_ = true}});
    EXPECT_EQ(server.read_datagram(ruvia::as_bytes("\x01")).status_, ruvia::http3_transport_status::accepted);
    server.set_max_client_streams_bidi(3);
    EXPECT_EQ(server.read_datagram(ruvia::as_bytes("\x02")).status_, ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(server.next_event());
    EXPECT_EQ(server.read_datagram(ruvia::as_bytes("\x03")).error_code_, ruvia::http3_error_code::id_error);
}

TEST(Ruvia, http3_datagrams_abort_only_an_open_request_without_datagram_semantics) {
    http3_peers peers({.settings_ = {.enable_h3_datagram_ = true}, .enable_connect_protocol_ = true}, {.settings_ = {.enable_h3_datagram_ = true}});
    ASSERT_TRUE(peers.exchange_settings());
    constexpr std::array websocket{ruvia::http_header_view{"sec-websocket-version", "13"}, ruvia::http_header_view{"capsule-protocol", "?1"}};
    EXPECT_EQ(peers.client_.submit_request_head(0, {.method_ = "CONNECT", .protocol_ = "websocket", .authority_ = "example.test", .headers_ = websocket}), ruvia::http_submit_status::invalid_message);
    constexpr std::array repeated{ruvia::http_header_view{"capsule-protocol", "?1"}, ruvia::http_header_view{"Capsule-Protocol", "?1"}};
    EXPECT_EQ(peers.client_.submit_request_head(0, {.method_ = "CONNECT", .protocol_ = "example", .authority_ = "example.test", .headers_ = repeated}), ruvia::http_submit_status::invalid_message);
    constexpr std::array disabled{ruvia::http_header_view{"capsule-protocol", "?0"}};
    const auto heads = std::to_array<ruvia::http_request_head_view>({
        {.authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()},
        {.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()},
        {.method_ = "CONNECT", .authority_ = "example.test:443"},
        {.method_ = "CONNECT", .protocol_ = "websocket", .authority_ = "example.test", .headers_ = websocket, .field_source_ = ruvia::http_request_field_source::forwarded},
        {.method_ = "CONNECT", .protocol_ = "example", .authority_ = "example.test", .headers_ = disabled},
    });
    ruvia::http_stream_id id = 0;
    for (const auto& head : heads) {
        ASSERT_TRUE(peers.deliver_request_head(id, head)) << id;
        EXPECT_FALSE(peers.client_.datagram_prefix(id));
        EXPECT_FALSE(peers.server_.datagram_prefix(id));
        const std::string wire(1, static_cast<char>(id / 4));
        ASSERT_EQ(peers.server_.read_datagram(ruvia::as_bytes(wire)).status_, ruvia::http3_transport_status::accepted);
        http3_event_log rejected;
        drain_events(peers.server_, rejected);
        EXPECT_TRUE(has_local_reset_pair(rejected, id, ruvia::http3_error_code::datagram_error));
        EXPECT_TRUE(rejected.datagrams_.empty());
        ASSERT_EQ(peers.server_.close_stream(id, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
        drain_events(peers.server_, rejected);
        ASSERT_EQ(rejected.closes_.size(), 1U);
        EXPECT_EQ(rejected.closes_.front().error(), ruvia::http3_error_code::datagram_error);
        EXPECT_EQ(rejected.closes_.front().source(), ruvia::http_stream_close_source::local);
        id += 4;
    }
    ASSERT_TRUE(peers.deliver_request_head(id, get_request_head));
    const std::string late(1, static_cast<char>(id / 4));
    EXPECT_EQ(peers.server_.read_datagram(ruvia::as_bytes(late)).status_, ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(peers.server_.next_event());
    ASSERT_TRUE(submit_no_content_response(peers.server_, id));
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.ended(id));

    // RFC 9297 §3.4: the sender cannot generate this pair, but the
    // receiver must treat a repeated indication as absent.
    id += 4;
    const auto duplicate = std::to_array<http3_wire_field>({{":method", "CONNECT"}, {":protocol", "example"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"capsule-protocol", "?1"}, {"capsule-protocol", "?1"}});
    ASSERT_TRUE(receive_request(peers, duplicate, false, id).head_);
    EXPECT_FALSE(peers.server_.datagram_prefix(id));
    const std::string wire(1, static_cast<char>(id / 4));
    ASSERT_EQ(peers.server_.read_datagram(ruvia::as_bytes(wire)).status_, ruvia::http3_transport_status::accepted);
    http3_event_log rejected;
    drain_events(peers.server_, rejected);
    EXPECT_TRUE(has_local_reset_pair(rejected, id, ruvia::http3_error_code::datagram_error));
}

TEST(Ruvia, http3_rejected_connect_discards_datagrams_without_canceling_the_error_response) {
    http3_peers peers({.settings_ = {.enable_h3_datagram_ = true}, .enable_connect_protocol_ = true}, {.settings_ = {.enable_h3_datagram_ = true}});
    ASSERT_TRUE(peers.exchange_settings());
    constexpr std::array headers{ruvia::http_header_view{"capsule-protocol", "?1"}};
    ASSERT_TRUE(peers.deliver_request_head(0, {.method_ = "CONNECT", .protocol_ = "example", .authority_ = "example.test", .headers_ = headers}));
    ASSERT_TRUE(peers.client_.datagram_prefix(0));

    ruvia::http_response response;
    response.status(ruvia::http_status::forbidden);
    ASSERT_TRUE(peers.server_.submit_streaming_response_head(0, std::move(response)));
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.headers_.size(), 1U);
    ASSERT_TRUE(client.headers_.front().status_);
    EXPECT_EQ(client.headers_.front().status_->status(), ruvia::http_status::forbidden);
    constexpr std::array<std::byte, 1> datagram{};
    for (auto* endpoint : {&peers.server_, &peers.client_}) {
        EXPECT_FALSE(endpoint->datagram_prefix(0));
        ASSERT_EQ(endpoint->read_datagram(datagram).status_, ruvia::http3_transport_status::accepted);
        EXPECT_FALSE(endpoint->next_event());
    }
    ASSERT_EQ(peers.server_.submit_data(0, "denied", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.data(0), "denied");
    EXPECT_TRUE(client.ended(0));
}

TEST(Ruvia, http3_datagram_overtaking_response_only_capsule_negotiation_waits_for_final_head) {
    http3_peers peers({.settings_ = {.enable_h3_datagram_ = true}, .enable_connect_protocol_ = true}, {.settings_ = {.enable_h3_datagram_ = true}});
    ASSERT_TRUE(peers.exchange_settings());
    for (const auto id : {0U, 4U}) {
        ASSERT_TRUE(peers.deliver_request_head(id, {.method_ = "CONNECT", .protocol_ = "example", .authority_ = "example.test"}));
        const std::array datagram{static_cast<std::byte>(id / 4)};
        ASSERT_EQ(peers.client_.read_datagram(datagram).status_, ruvia::http3_transport_status::accepted);
        EXPECT_FALSE(peers.client_.next_event());
        http3_event_log client;
        const auto hints = wire_headers({{":status", "103"}});
        ASSERT_EQ(receive_http3_wire_response(peers, id, hints, false, client).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(client.headers_.size(), 1U);
        EXPECT_FALSE(peers.client_.datagram_prefix(id));

        const auto final = wire_headers({{":status", "200"}, {"capsule-protocol", id == 0 ? "?0" : "?1"}});
        ASSERT_EQ(receive_http3_wire_response(peers, id, final, false, client).status_, ruvia::http3_transport_status::accepted);
        if (id == 0) {
            EXPECT_TRUE(has_local_reset_pair(client, id, ruvia::http3_error_code::datagram_error));
            EXPECT_EQ(client.headers_.size(), 1U);
        } else {
            EXPECT_TRUE(client.transport_actions_.empty());
            ASSERT_TRUE(peers.client_.datagram_prefix(id));
            ASSERT_EQ(peers.client_.read_datagram(datagram).status_, ruvia::http3_transport_status::accepted);
            auto event = peers.client_.next_event();
            EXPECT_TRUE(event && event->datagram());
        }
    }
}

TEST(Ruvia, http3_datagrams_follow_capsule_negotiation_and_each_stream_half) {
    http3_peers peers({.settings_ = {.enable_h3_datagram_ = true}, .enable_connect_protocol_ = true}, {.settings_ = {.enable_h3_datagram_ = true}});
    ASSERT_TRUE(peers.exchange_settings());
    ASSERT_TRUE(peers.deliver_request_head(0, {.method_ = "CONNECT", .protocol_ = "example", .authority_ = "example.test"}));
    EXPECT_FALSE(peers.client_.datagram_prefix(0));
    ruvia::http_response response;
    response.header("Capsule-Protocol", "?1;v=2");
    ASSERT_TRUE(peers.server_.submit_connect_response_head(0, response));
    http3_event_log client, server;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_TRUE(peers.client_.datagram_prefix(0));
    ASSERT_TRUE(peers.server_.datagram_prefix(0));
    ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.tunnel_ended(0));
    EXPECT_FALSE(peers.client_.datagram_prefix(0));
    const std::string empty(1, '\0');
    ASSERT_EQ(peers.server_.read_datagram(ruvia::as_bytes(empty)).status_, ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(peers.server_.next_event());
    EXPECT_TRUE(peers.server_.datagram_prefix(0));
    ASSERT_EQ(peers.client_.read_datagram(ruvia::as_bytes(empty)).status_, ruvia::http3_transport_status::accepted);
    auto event = peers.client_.next_event();
    ASSERT_TRUE(event && event->datagram());
    EXPECT_TRUE(event->datagram()->bytes().empty());
    ASSERT_EQ(peers.server_.finish_stream(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.tunnel_ended(0));
    EXPECT_FALSE(peers.server_.datagram_prefix(0));
    ASSERT_EQ(peers.client_.read_datagram(ruvia::as_bytes(empty)).status_, ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(peers.client_.next_event());
}

TEST(Ruvia, http3_origin_ignores_empty_entries_and_preserves_control_frame_order) {
    for (const bool split : {false, true}) {
        http3_peers peers({}, {.receive_origin_advertisements_ = true});
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log log;
        std::string origins(2, '\0');
        constexpr std::string_view valid = "https://example.test";
        for (const auto origin : {std::string_view("https://a{b}.test"), std::string_view("https://*.test:8443"), valid}) {
            origins.push_back('\0');
            origins.push_back(static_cast<char>(origin.size()));
            origins.append(origin);
        }
        origins.append(2, '\0');
        std::string wire;
        append_http3_wire_frame(wire, 0x0c, origins);
        wire += wire_goaway(0);
        append_http3_wire_frame(wire, 0x0c, std::string_view("\0\0", 2));
        std::string_view bytes(wire);
        while (!bytes.empty()) {
            const auto chunk = bytes.substr(0, split ? 1 : bytes.size());
            const auto read = receive_http3_wire(peers.client_, 3, chunk, false, peers.timestamp_, log);
            ASSERT_EQ(read.status_, ruvia::http3_transport_status::accepted);
            EXPECT_EQ(read.credit_bytes_, chunk.size());
            bytes.remove_prefix(chunk.size());
        }
        EXPECT_EQ(log.sequence_, "OGO");
        EXPECT_EQ(log.origins_, (std::vector<std::vector<std::string>>{{std::string(valid)}, {}}));
        wire.clear();
        append_http3_wire_frame(wire, 0x0c, std::string_view("\0\x02x", 3));
        EXPECT_EQ(receive_http3_wire(peers.client_, 3, wire, false, peers.timestamp_, log).error_code_, ruvia::http3_error_code::frame_error);
    }
}

TEST(Ruvia, http3_origin_checks_entry_length_against_frame_before_local_budget) {
    const auto check = [](std::size_t available, bool prefix_only) {
        auto client = ruvia::http3_connection::client({.settings_ = {.max_field_section_size_ = 8}, .receive_origin_advertisements_ = true});
        std::uint64_t timestamp = 1;
        http3_event_log log;
        // Stream type, empty SETTINGS, then ORIGIN with a split 16-bit Origin-Len.
        std::string control("\0\x04\0", 3);
        std::string entry("\0\x09", 2);
        entry.append(available, 'x');
        append_http3_wire_frame(control, 0x0c, entry);
        const std::string_view wire(control);
        ASSERT_EQ(receive_http3_wire(client, 3, wire.substr(0, 6), false, timestamp, log).status_, ruvia::http3_transport_status::accepted);
        // Only nine bytes can fit the entry without truncating it or
        // leaving a stray byte. No origin text is needed to decide.
        const auto result = receive_http3_wire(client, 3, wire.substr(6, prefix_only ? 1 : std::string_view::npos), false, timestamp, log);
        EXPECT_EQ(result.error_code_, available == 9 ? ruvia::http3_error_code::excessive_load : ruvia::http3_error_code::frame_error);
        EXPECT_TRUE(log.origins_.empty());
    };
    for (const auto available : {8U, 9U, 10U}) {
        check(available, false);
        check(available, true);
    }
}

TEST(Ruvia, http3_origin_split_length_must_fit_even_with_a_zero_low_octet) {
    for (const bool fits : {false, true}) {
        auto client = ruvia::http3_connection::client({.receive_origin_advertisements_ = true});
        std::uint64_t timestamp = 1;
        http3_event_log log;
        // The high octet alone requires 256 text bytes plus the two-byte length.
        std::string control("\0\x04\0\x0c\x41", 5);
        control.push_back(fits ? '\x02' : '\x01');
        control.push_back('\x01');
        const auto result = receive_http3_wire(client, 3, control, false, timestamp, log);
        EXPECT_TRUE(log.origins_.empty());
        if (!fits) {
            EXPECT_EQ(result.error_code_, ruvia::http3_error_code::frame_error);
            continue;
        }
        ASSERT_EQ(result.status_, ruvia::http3_transport_status::accepted);
        const std::string label(61, 'a');
        const auto origin = "https://" + label + "." + label + "." + label + "." + label + "b";
        ASSERT_EQ(receive_http3_wire(client, 3, '\0' + origin, false, timestamp, log).status_, ruvia::http3_transport_status::accepted);
        EXPECT_EQ(log.origins_, (std::vector<std::vector<std::string>>{{origin}}));
    }
}

TEST(Ruvia, http3_origin_rejects_a_lone_length_octet_before_payload) {
    auto client = ruvia::http3_connection::client({.receive_origin_advertisements_ = true});
    std::uint64_t timestamp = 1;
    http3_event_log log;
    const std::string_view control("\0\x04\0\x0c\x01", 5);
    EXPECT_EQ(receive_http3_wire(client, 3, control, false, timestamp, log).error_code_, ruvia::http3_error_code::frame_error);
    EXPECT_TRUE(log.origins_.empty());
}

TEST(Ruvia, http3_origin_distinguishes_oversized_frames_from_pending_acknowledgements) {
    using status = ruvia::http_submit_status;
    http3_peers peers({.settings_ = {.max_stream_output_bytes_ = 66}}, {.receive_origin_advertisements_ = true});
    ASSERT_TRUE(peers.exchange_settings());
    // A 64-byte payload needs a two-byte length, so the frame costs 67.
    const auto origin = "https://" + std::string(54, 'a');
    const auto shorter = std::string_view(origin).substr(0, origin.size() - 1);
    EXPECT_EQ(peers.server_.submit_origin_advertisement({origin}), status::invalid_message);
    ASSERT_EQ(peers.server_.submit_origin_advertisement({shorter}), status::accepted);
    EXPECT_EQ(peers.server_.submit_origin_advertisement({origin}), status::invalid_message);
    EXPECT_EQ(peers.server_.submit_origin_advertisement({}), status::backpressured);
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.origins_, (std::vector<std::vector<std::string>>{{std::string(shorter)}}));
    EXPECT_EQ(peers.server_.submit_origin_advertisement({}), status::accepted);
}

TEST(Ruvia, http3_origin_frame_advertising_budget_offer_and_drain) {
    // 1. Initial, dynamic, empty, role-checked, and invalid ORIGIN (and client opt-in gating).
    {
        constexpr std::array<std::string_view, 1> gated{"https://example.test"};
        http3_peers default_off({.origins_ = gated});
        http3_event_log off_log;
        ASSERT_TRUE(default_off.to_client(off_log));
        EXPECT_TRUE(off_log.origins_.empty());
    }
    {
        constexpr std::array<std::string_view, 2> init{"https://example.test", "https://api.example.test:8443"};
        http3_peers peers({.origins_ = init}, {.receive_origin_advertisements_ = true});
        http3_event_log clog;
        ASSERT_TRUE(peers.to_client(clog));
        EXPECT_EQ(clog.origins_, (std::vector<std::vector<std::string>>{{"https://example.test", "https://api.example.test:8443"}}));
        constexpr std::array<std::string_view, 1> dyn{"https://cdn.example.test"}, bad{"not-an-origin"};
        EXPECT_EQ(peers.client_.submit_origin_advertisement(dyn), ruvia::http_submit_status::invalid_state);
        EXPECT_EQ(peers.server_.submit_origin_advertisement(dyn), ruvia::http_submit_status::accepted);
        EXPECT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);
        EXPECT_THROW((void)ruvia::http3_connection::server({.origins_ = bad}), std::invalid_argument);
        EXPECT_EQ(peers.server_.submit_origin_advertisement(bad), ruvia::http_submit_status::invalid_message);
        clog.clear();
        ASSERT_TRUE(peers.to_client(clog));
        EXPECT_EQ(clog.origins_, (std::vector<std::vector<std::string>>{{"https://cdn.example.test"}, {}}));
    }
    // 2. Fragmented ORIGIN frames share control ACK budget.
    {
        constexpr std::array<std::string_view, 1> init{"https://initial.example.test"};
        constexpr std::array<std::string_view, 3> dyn{"https://example.test", "https://api.example.test:8443", "https://cdn.example.test"};
        constexpr auto budget = 3 + 2 * dyn.size() + dyn[0].size() + dyn[1].size() + dyn[2].size() + 2;
        http3_peers peers({.settings_ = {.max_stream_output_bytes_ = budget}, .origins_ = init}, {.receive_origin_advertisements_ = true});
        ASSERT_EQ(peers.server_.submit_origin_advertisement(dyn), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);
        http3_event_log clog;
        std::vector<http3_withheld_acknowledgement> withheld;
        ASSERT_TRUE(relay_http3(peers.server_, peers.client_, clog, peers.timestamp_, &withheld, 1));
        EXPECT_EQ(clog.origins_.size(), 3U);
        EXPECT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::backpressured);
        std::size_t ctrl_bytes = 0;
        for (const auto& ack : withheld) {
            if (ack.stream_id_ == 3) {
                ctrl_bytes += ack.bytes_;
            } else {
                ASSERT_EQ(peers.server_.acknowledge_output(ack.stream_id_, ack.bytes_), ruvia::http3_transport_status::accepted);
            }
        }
        ASSERT_EQ(peers.server_.acknowledge_output(3, ctrl_bytes - budget + 1), ruvia::http3_transport_status::accepted);
        EXPECT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::backpressured);
        ASSERT_EQ(peers.server_.acknowledge_output(3, budget - 1), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.server_.submit_origin_advertisement(dyn), ruvia::http_submit_status::accepted);
        clog.clear();
        ASSERT_TRUE(peers.to_client(clog));
        EXPECT_EQ(clog.origins_.size(), 1U);
    }
    // 3. ORIGIN offer survives appends & earlier control ACK.
    {
        http3_peers peers({}, {.receive_origin_advertisements_ = true});
        http3_event_log clog;
        std::vector<http3_withheld_acknowledgement> withheld;
        ASSERT_TRUE(peers.to_client(clog, &withheld));
        ASSERT_EQ(peers.server_.submit_origin_advertisement({"https://a.test"}), ruvia::http_submit_status::accepted);
        ruvia::http3_stream_output offer;
        ASSERT_EQ(peers.server_.peek_output(1024, offer).status_, ruvia::http3_transport_status::accepted);
        ASSERT_TRUE(acknowledge_http3(peers.server_, withheld));
        ASSERT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.server_.submit_origin_advertisement({"https://second.example.test", "https://third.example.test"}), ruvia::http_submit_status::accepted);
        const auto bytes = offer.byte_size();
        ASSERT_EQ(peers.server_.commit_output(3, bytes), ruvia::http3_transport_status::accepted);
        for (std::size_t i = 0; i < offer.buffer_count_; ++i) {
            ASSERT_EQ(receive_http3_wire(peers.client_, 3, ruvia::as_chars(offer.buffers_[i]), false, peers.timestamp_, clog).status_, ruvia::http3_transport_status::accepted);
        }
        ASSERT_EQ(peers.server_.acknowledge_output(3, bytes), ruvia::http3_transport_status::accepted);
        ASSERT_TRUE(relay_http3(peers.server_, peers.client_, clog, peers.timestamp_, nullptr, 7));
        EXPECT_EQ(clog.origins_, (std::vector<std::vector<std::string>>{{"https://a.test"}, {}, {"https://second.example.test", "https://third.example.test"}}));
        EXPECT_TRUE(peers.server_.output_flushed(3));
    }
    // 4. ORIGIN ACK skips GOAWAY between advertisements & drain waits for queued control output.
    {
        http3_peers peers({.settings_ = {.max_stream_output_bytes_ = 3}}, {.receive_origin_advertisements_ = true});
        ASSERT_TRUE(peers.exchange_settings());
        ASSERT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);
        ruvia::http3_stream_output out;
        ASSERT_EQ(peers.server_.peek_output(1, out).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.server_.commit_output(3, 1), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.client_.read_stream(3, out.buffers_[0], ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.server_.acknowledge_output(3, 1), ruvia::http3_transport_status::accepted);
        http3_event_log clog;
        std::vector<http3_withheld_acknowledgement> withheld;
        ASSERT_TRUE(peers.to_client(clog, &withheld));
        ASSERT_EQ(peers.server_.begin_drain(), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_client(clog, &withheld));
        std::size_t bytes = 0;
        for (const auto& ack : withheld) {
            bytes += ack.bytes_;
        }
        ASSERT_EQ(peers.server_.acknowledge_output(3, bytes - 2), ruvia::http3_transport_status::accepted);
        EXPECT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::backpressured);
        ASSERT_EQ(peers.server_.acknowledge_output(3, 1), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.server_.acknowledge_output(3, 1), ruvia::http3_transport_status::accepted);
        ASSERT_TRUE(peers.to_client(clog));
        EXPECT_EQ(clog.origins_.size(), 3U);
    }
    {
        http3_peers peers({}, {.receive_origin_advertisements_ = true});
        ASSERT_TRUE(peers.exchange_settings());
        ASSERT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);
        EXPECT_FALSE(peers.server_.output_flushed(3));
        ruvia::http3_stream_output first;
        ASSERT_EQ(peers.server_.peek_output(1, first).status_, ruvia::http3_transport_status::accepted);
        EXPECT_EQ(peers.server_.commit_output(3, 2), ruvia::http3_transport_status::invalid_state);
        ASSERT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
        http3_event_log clog;
        std::size_t committed = 0;
        for (; committed < 64; ++committed) {
            ruvia::http3_stream_output out;
            if (peers.server_.peek_output(64, out).status_ == ruvia::http3_transport_status::would_block) {
                break;
            }
            ASSERT_EQ(peers.server_.commit_output(3, 1), ruvia::http3_transport_status::accepted);
            ASSERT_EQ(peers.client_.read_stream(3, out.buffers_[0].first(1), ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
            drain_events(peers.client_, clog);
            if (clog.origins_.empty() || clog.goaways_.empty()) {
                EXPECT_FALSE(peers.server_.drained());
            }
        }
        EXPECT_EQ(clog.goaways_.size(), 1U);
        EXPECT_EQ(clog.origins_.size(), 1U);
        EXPECT_TRUE(peers.server_.output_flushed(3) && peers.server_.drained());
        ASSERT_EQ(peers.server_.acknowledge_output(3, committed), ruvia::http3_transport_status::accepted);
    }
}

TEST(Ruvia, http3_priority_update_checks_request_id_before_ignoring_long_extension_values) {
    for (const auto id : {64U, 65U, 68U}) {
        http3_peers peers({.settings_ = {.max_concurrent_streams_ = 16}});
        ASSERT_TRUE(peers.exchange_settings());
        peers.server_.set_max_client_streams_bidi(17);
        http3_event_log log;
        std::string payload;
        append_quic_varint(payload, id);
        payload.append("extension=\"").append(4096, 'x').push_back('"');
        std::string wire;
        append_http3_wire_frame(wire, 0xf0700, payload);
        const auto split = wire.size() - payload.size() + 1;
        wire += wire_goaway(0);
        ASSERT_EQ(receive_http3_wire(peers.server_, 2, std::string_view(wire).substr(0, split), false, peers.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
        const auto result = receive_http3_wire(peers.server_, 2, std::string_view(wire).substr(split), false, peers.timestamp_, log);
        if (id == 64) {
            EXPECT_EQ(result.status_, ruvia::http3_transport_status::accepted);
            EXPECT_EQ(log.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{0}));
        } else {
            EXPECT_EQ(result.error_code_, ruvia::http3_error_code::id_error);
            EXPECT_TRUE(log.goaways_.empty());
            EXPECT_FALSE(peers.server_.peer_draining());
        }
    }
}

TEST(Ruvia, http3_priority_headers_updates_push_credit_and_varint_boundary) {
    // 1. MAX_PUSH_ID credit across varint boundary preserves following PRIORITY_UPDATE.
    {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        server.clear();
        std::string control, credit, priority;
        append_http3_wire_frame(control, 0x0d, std::string_view("\0", 1));
        append_quic_varint(credit, 64);
        append_http3_wire_frame(control, 0x0d, credit);
        const auto split = control.size() - 1;
        append_quic_varint(priority, 0);
        priority.append("u=1, i");
        append_http3_wire_frame(control, 0xf0700, priority);
        ASSERT_EQ(receive_http3_wire(peers.server_, 2, std::string_view(control).substr(0, split), false, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(receive_http3_wire(peers.server_, 2, std::string_view(control).substr(split), false, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
        const auto p = peers.server_.stream_priority(0);
        ASSERT_TRUE(p && p->urgency_.value() == 1 && p->incremental_);
        ASSERT_TRUE(peers.send_request(4, {.authority_ = "example.test", .target_ = "/next"}, true, server));
        ASSERT_TRUE(submit_no_content_response(peers.server_, 4).has_value());
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_TRUE(client.ended(4));
    }
    // 2. Request Priority header, PRIORITY_UPDATE, and response Priority partial override.
    {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log slog, clog;
        constexpr std::array prio_hdr{ruvia::http_header_view{"priority", "u=1"}};
        ASSERT_TRUE(peers.send_request(0, {.authority_ = "example.test", .target_ = "/resource", .headers_ = prio_hdr}, true, slog));
        ASSERT_TRUE(peers.send_request(4, get_request_head, true, slog));
        EXPECT_EQ(peers.server_.stream_priority(0)->urgency_.value(), 1);
        EXPECT_EQ(peers.server_.stream_priority(4)->urgency_.value(), 3);

        ASSERT_EQ(peers.client_.submit_priority_update(0, {.urgency_ = 5, .incremental_ = true}), ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_server(slog));
        EXPECT_TRUE(peers.server_.stream_priority(0)->urgency_.value() == 5 && peers.server_.stream_priority(0)->incremental_);

        ruvia::http_response resp;
        resp.header("Priority", "u=2");
        resp.body("prioritized");
        ASSERT_TRUE(submit_buffered_response(peers.server_, 0, resp));
        EXPECT_TRUE(peers.server_.stream_priority(0)->urgency_.value() == 2 && peers.server_.stream_priority(0)->incremental_);
        ASSERT_TRUE(peers.to_client(clog));
        EXPECT_EQ(clog.headers_[0].field("priority"), "u=2");

        ASSERT_EQ(peers.client_.submit_priority_update(4, {.urgency_ = 6, .incremental_ = true}), ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_server(slog));
        ruvia::http_response r2;
        // Forward received metadata: an out-of-range urgency must not
        // override the stream, but the valid incremental member still does.
        const std::array received{ruvia::http_header_view{"Priority", "u=9, i=?0"}};
        ASSERT_TRUE(ruvia::merge_http_304_response_headers(r2, received));
        ASSERT_TRUE(submit_buffered_response(peers.server_, 4, r2));
        EXPECT_TRUE(peers.server_.stream_priority(4)->urgency_.value() == 6 && !peers.server_.stream_priority(4)->incremental_);
    }
    // 3. PRIORITY_UPDATE resets defaults across 1-byte/2-byte varint boundary (60/64) and beats later header.
    {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log slog;
        constexpr std::array headers{ruvia::http_header_view{"priority", R"(u=7;marker, i, extension=(3.14;a "x\\y" :YWJj:);*flag)"}};
        for (std::uint64_t id = 0; id <= 64; id += 4) {
            ASSERT_TRUE(peers.send_request(id, {.authority_ = "example.test", .target_ = "/resource", .headers_ = headers}, true, slog));
        }
        const auto upd = [&](ruvia::http_stream_id id, ruvia::http_priority_fields f, std::uint8_t u, bool inc) {
            ASSERT_EQ(peers.client_.submit_priority_update(id, f), ruvia::http_submit_status::accepted);
            ASSERT_TRUE(peers.to_server(slog));
            EXPECT_EQ(peers.server_.stream_priority(id)->urgency_.value(), u);
            EXPECT_EQ(peers.server_.stream_priority(id)->incremental_, inc);
        };
        upd(60, {.incremental_ = true}, 3, true);
        upd(64, {.urgency_ = 0}, 0, false);
        upd(64, {}, 3, false);
    }
    {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log slog;
        constexpr std::array fields{ruvia::http_header_view{"priority", "u=7"}};
        ASSERT_EQ(peers.client_.submit_request_head(0, {.authority_ = "example.test", .target_ = "/resource", .headers_ = fields}), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.client_.block_stream(0), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.client_.submit_priority_update(0, {.urgency_ = 1}), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.client_.submit_priority_update(0, {.incremental_ = true}), ruvia::http_submit_status::accepted);
        ASSERT_TRUE(relay_http3(peers.client_, peers.server_, slog, peers.timestamp_, nullptr, 1));
        ASSERT_TRUE(slog.headers_.empty());
        ASSERT_EQ(peers.client_.unblock_stream(0), ruvia::http3_transport_status::accepted);
        ASSERT_TRUE(peers.to_server(slog));
        EXPECT_EQ(slog.headers_[0].field("priority"), "u=7");
        EXPECT_TRUE(peers.server_.stream_priority(0)->urgency_.value() == 3 && peers.server_.stream_priority(0)->incremental_);
    }
}

TEST(Ruvia, http3_priority_updates_stop_when_the_response_half_closes_during_upload) {
    for (const bool cancel : {false, true}) {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, {.method_ = "POST", .authority_ = "example.test"}, false, server));
        if (cancel) {
            ASSERT_EQ(peers.client_.shutdown_stream_read(0), ruvia::http3_transport_status::accepted);
        } else {
            ruvia::http_response response;
            ASSERT_TRUE(submit_buffered_response(peers.server_, 0, response));
            ASSERT_TRUE(peers.to_client(client));
            ASSERT_TRUE(client.ended(0));
        }
        EXPECT_EQ(peers.client_.submit_priority_update(0, {.urgency_ = 1}), ruvia::http_submit_status::closed);
    }
}

TEST(Ruvia, http3_blocked_response_stays_blocked_across_headers_and_priority_updates) {
    for (const bool block_before_head : {false, true}) {
        http3_peers peers({}, {.settings_ = {.qpack_max_dtable_capacity_ = 0}});
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));
        if (block_before_head) {
            ASSERT_EQ(peers.server_.block_stream(0), ruvia::http3_transport_status::accepted);
        }
        ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
        if (!block_before_head) {
            ASSERT_EQ(peers.server_.block_stream(0), ruvia::http3_transport_status::accepted);
            ASSERT_EQ(peers.client_.submit_priority_update(0, {.urgency_ = 0}), ruvia::http_submit_status::accepted);
            ASSERT_TRUE(peers.to_server(server));
        }
        ASSERT_TRUE(submit_no_content_response(peers.server_, 4).has_value());
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_TRUE(client.ended(4));
        EXPECT_FALSE(client.names_message(0));
        EXPECT_FALSE(peers.server_.output_flushed(0));

        ASSERT_EQ(peers.server_.unblock_stream(0), ruvia::http3_transport_status::accepted);
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_TRUE(client.ended(0));
        EXPECT_TRUE(peers.server_.output_flushed(0));
    }
}

TEST(Ruvia, http3_priority_updates_reschedule_queued_response_data) {
    struct sched_case final {
        ruvia::http_priority_fields update_;
        ruvia::http_priority effective_;
        ruvia::http_stream_id first_stream_;
        bool interleaved_;
    };
    const sched_case cases[]{{{}, {3, false}, 4, false}, {{.urgency_ = 2}, {2, false}, 0, false}, {{.urgency_ = 2, .incremental_ = true}, {2, true}, 0, true}};
    const std::string body0(4096, 'a'), body4(4096, 'b');
    for (const auto& tc : cases) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log slog, clog;
        constexpr std::array f0{ruvia::http_header_view{"priority", "u=0, i"}}, f4{ruvia::http_header_view{"priority", "u=2, i"}};
        ASSERT_TRUE(peers.send_request(0, {.authority_ = "example.test", .target_ = "/first", .headers_ = f0}, true, slog));
        ASSERT_TRUE(peers.send_request(4, {.authority_ = "example.test", .target_ = "/second", .headers_ = f4}, true, slog));
        for (const auto& [id, body] : {std::pair{0U, std::string_view(body0)}, std::pair{4U, std::string_view(body4)}}) {
            ruvia::http_response resp;
            resp.body(body);
            ASSERT_TRUE(submit_buffered_response(peers.server_, id, resp));
        }
        ASSERT_EQ(peers.client_.submit_priority_update(0, tc.update_), ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_server(slog));
        EXPECT_EQ(peers.server_.stream_priority(0)->urgency_, tc.effective_.urgency_);
        EXPECT_EQ(peers.server_.stream_priority(0)->incremental_, tc.effective_.incremental_);
        bool interleaved = false;
        ASSERT_TRUE(relay_http3(peers.server_, peers.client_, [&](const ruvia::http3_event& ev) {
            if (const auto* d = ev.data(); d && d->stream_id() != tc.first_stream_ && !clog.ended(tc.first_stream_)) {
                interleaved = true;
            }
            clog(ev);
        }, peers.timestamp_, nullptr, 1024));
        EXPECT_EQ(clog.body_.front().first, tc.first_stream_);
        EXPECT_EQ(interleaved, tc.interleaved_);
        EXPECT_EQ(clog.data(0), body0);
        EXPECT_EQ(clog.data(4), body4);
    }
}

TEST(Ruvia, http3_request_enforces_content_length_and_interleaves_partial_header_blocks) {
    // 1. Declared Content-Length short/overrun value failures vs post-finish throws.
    {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        constexpr std::array fields{ruvia::http_header_view{"Content-Type", "application/octet-stream"}};
        ASSERT_EQ(peers.client_.submit_request_head(0, {.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .headers_ = fields, .content_ = ruvia::http_request_content_plan::streaming(5)}), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.client_.submit_data(0, "abc").status_, ruvia::http_data_submit_status::complete);
        EXPECT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::invalid_message);
        const auto over = peers.client_.submit_data(0, "def");
        EXPECT_EQ(over.status_, ruvia::http_data_submit_status::invalid_message);
        EXPECT_EQ(over.consumed_bytes_, 0U);
        ASSERT_EQ(peers.client_.submit_data(0, "de").status_, ruvia::http_data_submit_status::complete);
        ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
        http3_event_log slog;
        ASSERT_TRUE(peers.to_server(slog));
        EXPECT_EQ(slog.data(0), "abcde");
        EXPECT_TRUE(slog.ended(0));
        EXPECT_THROW((void)peers.client_.finish_stream(0), std::logic_error);
        EXPECT_THROW((void)peers.client_.submit_data(0, "f"), std::logic_error);
    }
    // 2. Concurrent streams interleave partial HEADERS blocks.
    {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        ASSERT_EQ(peers.client_.submit_request_head(0, get_request_head), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.client_.submit_request_head(4, get_request_head), ruvia::http_submit_status::accepted);
        std::vector<std::byte> s0, s4;
        ruvia::http3_stream_output out;
        while (peers.client_.peek_output(64 * 1024, out).status_ == ruvia::http3_transport_status::accepted) {
            const auto sz = out.byte_size();
            if (out.stream_id_ == 0 || out.stream_id_ == 4) {
                auto& dst = out.stream_id_ == 0 ? s0 : s4;
                for (std::size_t i = 0; i < out.buffer_count_; ++i) {
                    dst.insert(dst.end(), out.buffers_[i].begin(), out.buffers_[i].end());
                }
            } else {
                for (std::size_t i = 0; i < out.buffer_count_; ++i) {
                    ASSERT_EQ(peers.server_.read_stream(out.stream_id_, out.buffers_[i], out.fin_ ? ruvia::http_stream_end::end_stream : ruvia::http_stream_end::keep_open, 1).status_, ruvia::http3_transport_status::accepted);
                }
            }
            ASSERT_EQ(peers.client_.commit_output(out.stream_id_, sz), ruvia::http3_transport_status::accepted);
            if (sz != 0) {
                ASSERT_EQ(peers.client_.acknowledge_output(out.stream_id_, sz), ruvia::http3_transport_status::accepted);
            }
        }
        const auto split = s0.size() / 2;
        http3_event_log slog;
        ASSERT_EQ(peers.server_.read_stream(0, std::span(s0.data(), split), ruvia::http_stream_end::keep_open, 1).status_, ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(peers.server_.header_block_in_progress());
        ASSERT_EQ(peers.server_.read_stream(4, s4, ruvia::http_stream_end::end_stream, 2).status_, ruvia::http3_transport_status::accepted);
        drain_events(peers.server_, slog);
        EXPECT_TRUE(peers.server_.header_block_in_progress());
        ASSERT_EQ(peers.server_.read_stream(0, std::span(s0.data() + split, s0.size() - split), ruvia::http_stream_end::end_stream, 3).status_, ruvia::http3_transport_status::accepted);
        drain_events(peers.server_, slog);
        EXPECT_FALSE(peers.server_.header_block_in_progress());
        EXPECT_EQ(slog.headers_.size(), 2U);
    }
}

#endif  // defined(RUVIA_ENABLE_HTTP3)
