#include "ruvia/websocket_protocol.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <zlib.h>

#include "content_decoding_fixture.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/websocket_frame.h"
#include "websocket_fixture.h"

namespace {

using namespace ruvia;
using ruvia::test::ws::client;
using ruvia::test::ws::client_endpoint;
using ruvia::test::ws::drain;
using ruvia::test::ws::mask_source;
using ruvia::test::ws::window_probe_prefix;
using ruvia::test::ws::zero_mask;

}  // namespace

TEST(Ruvia, ws_public_server_protocol_controls_permessage_deflate_per_frame) {
    http_io_buffer input;
    websocket_protocol protocol(input, {.message_limit_ = protocol_byte_limit::unlimited(), .compression_ = websocket_compression{.enabled_ = true}, .deflater_ = {.compression_level_ = 6}});
    const std::string payload_value(200, 'x');

    EXPECT_TRUE(protocol.submit_frame(websocket_opcode::text, payload_value, {.compress_ = false}) == websocket_frame_submit_status::accepted);
    auto output = protocol.output_plan().frame_text();
    EXPECT_TRUE(!output.empty());
    if (!output.empty()) {
        EXPECT_TRUE((static_cast<unsigned char>(output[0]) & 0x40U) == 0);
    }
    EXPECT_TRUE(protocol.consume_output(output.size()) == websocket_output_consume_status::drained);

    EXPECT_TRUE(protocol.submit_frame(websocket_opcode::text, payload_value) == websocket_frame_submit_status::accepted);
    output = protocol.output_plan().frame_text();
    EXPECT_TRUE(!output.empty());
    if (!output.empty()) {
        EXPECT_TRUE((static_cast<unsigned char>(output[0]) & 0x40U) != 0);
    }
}

TEST(Ruvia, ws_public_server_protocol_preserves_transport_end_semantics) {
    http_io_buffer input;
    websocket_protocol protocol(input);
    EXPECT_TRUE(protocol.submit_close(websocket_close_status::normal_closure, "done") == websocket_close_submit_status::accepted);
    EXPECT_TRUE(protocol.output_plan().disposition() == websocket_transport_disposition::keep_open);
    const auto output = protocol.output_plan().frame_text();
    EXPECT_TRUE(!output.empty());
    EXPECT_TRUE(protocol.consume_output(output.size()) == websocket_output_consume_status::drained);
    // After our Close frame is sent, the protocol still awaits the peer's
    // Close; transport EOF terminates that wait without fabricating a reply.
    EXPECT_TRUE(protocol.output_plan().disposition() == websocket_transport_disposition::keep_open);
    protocol.notify_transport_eof();
    EXPECT_TRUE(protocol.output_plan().disposition() == websocket_transport_disposition::end_transport);
}

TEST(Ruvia, ws_public_server_eof_discards_pending_output_before_transport_end) {
    http_io_buffer input;
    websocket_protocol protocol(input);
    EXPECT_TRUE(protocol.submit_frame(websocket_opcode::text, "unsent") == websocket_frame_submit_status::accepted);
    const auto output = protocol.output_plan().frame_text();
    EXPECT_TRUE(output.size() > 1);
    EXPECT_TRUE(protocol.consume_output(1) == websocket_output_consume_status::pending);

    protocol.notify_transport_eof();
    const auto end = protocol.output_plan();
    EXPECT_TRUE(end.frame_text().empty());
    EXPECT_TRUE(end.disposition() == websocket_transport_disposition::end_transport);
    // The driver can finish its direction without consuming bytes discarded by EOF.
    EXPECT_TRUE(protocol.consume_output(end.frame_text().size()) == websocket_output_consume_status::drained);
    protocol.commit_transport_end();
    EXPECT_TRUE(protocol.abort() == websocket_abort_disposition::no_transport_action);
}

TEST(Ruvia, ws_public_server_keeps_pending_pong_before_peer_close) {
    http_io_buffer input;
    websocket_protocol protocol(input);
    EXPECT_TRUE(protocol.submit_close(websocket_close_status::normal_closure, "done") == websocket_close_submit_status::accepted);
    auto output = protocol.output_plan().frame_text();
    EXPECT_TRUE(!output.empty());
    EXPECT_TRUE(protocol.consume_output(output.size()) == websocket_output_consume_status::drained);

    // Masked client Ping("p") followed by an empty masked Close.
    input.append(
        std::string_view("\x89\x81\x01\x02\x03\x04q"
                         "\x88\x80\x05\x06\x07\x08",
            13));
    const auto ping = protocol.next_event();
    EXPECT_TRUE(ping && ping->ping() && ping->ping()->text() == "p");
    const auto close = protocol.next_event();
    EXPECT_TRUE(close && close->close() != nullptr);

    const auto plan = protocol.output_plan();
    EXPECT_EQ(plan.frame_text(), std::string_view("\x8a\x01p", 3));
    EXPECT_TRUE(plan.disposition() == websocket_transport_disposition::end_transport);
    EXPECT_TRUE(protocol.consume_output(plan.frame_text().size()) == websocket_output_consume_status::drained);
    protocol.commit_transport_end();
    EXPECT_TRUE(protocol.liveness_mode() == websocket_liveness_mode::inactive);
}

TEST(Ruvia, ws_public_client_server_exchange_and_partial_output) {
    mask_source source;
    http_io_buffer sender_input;
    auto sender = client(sender_input, source);
    http_io_buffer receiver_input;
    websocket_protocol receiver(receiver_input);
    const std::string payload_value(65536, '\xff');
    for (unsigned round = 0; round < 3; ++round) {
        EXPECT_TRUE(sender.submit_frame(websocket_opcode::binary, payload_value) == websocket_frame_submit_status::accepted);
        const std::string wire(sender.output_plan().frame_text());
        EXPECT_TRUE((static_cast<unsigned char>(wire[1]) & 0x80U) != 0);
        EXPECT_TRUE(sender.consume_output(wire.size() + 1) == websocket_output_consume_status::out_of_range);
        EXPECT_TRUE(sender.consume_output(1) == websocket_output_consume_status::pending);
        EXPECT_EQ(sender.output_plan().frame_text(), std::string_view(wire).substr(1));
        EXPECT_TRUE(sender.consume_output(wire.size() - 1) == websocket_output_consume_status::drained);
        receiver_input.append(std::string_view(wire).substr(0, 5));
        EXPECT_TRUE(!receiver.next_event());
        receiver_input.append(std::string_view(wire).substr(5));
        const auto event = receiver.next_event();
        EXPECT_TRUE(event && event->message());
        if (!event || !event->message()) {
            return;
        }
        EXPECT_EQ(event->message()->text(), payload_value);
        EXPECT_TRUE(receiver.submit_frame(websocket_opcode::binary, event->message()->text()) == websocket_frame_submit_status::accepted);
        const auto reply = drain(receiver);
        EXPECT_TRUE((static_cast<unsigned char>(reply[1]) & 0x80U) == 0);
        sender_input.append(reply);
        const auto echo = sender.next_event();
        EXPECT_TRUE(echo && echo->message());
        if (!echo || !echo->message()) {
            return;
        }
        EXPECT_EQ(echo->message()->text(), payload_value);
    }
    EXPECT_EQ(source.calls_, 3U);
}

TEST(Ruvia, ws_public_client_fragmented_message_with_ping_and_close) {
    mask_source source;
    http_io_buffer input;
    auto connection = client(input, source);
    http_io_buffer server_input;
    websocket_protocol server(server_input);
    // A fragmented binary message with a control frame between fragments.
    const std::string wire(
        "\x02\x02"
        "ab"
        "\x89\x01"
        "p"
        "\x80\x02"
        "cd",
        11);
    input.append(wire);
    const auto ping = connection.next_event();
    EXPECT_TRUE(ping && ping->ping());
    const auto pong = drain(connection);
    server_input.append(pong);
    const auto pong_event = server.next_event();
    EXPECT_TRUE(pong_event && pong_event->pong() && pong_event->pong()->text() == "p");
    const auto message = connection.next_event();
    EXPECT_TRUE(message && message->message() && message->message()->text() == "abcd");
    EXPECT_TRUE(server.submit_close(websocket_close_status::normal_closure, "done") == websocket_close_submit_status::accepted);
    const auto close = drain(server);
    input.append(close);
    const auto closed = connection.next_event();
    EXPECT_TRUE(closed && closed->close() && closed->close()->close_code() == websocket_close_status::normal_closure);
    // RFC 6455 section 7.1.1: the server closes the transport first, so the
    // client flushes its echo and keeps the transport open until server EOF.
    EXPECT_TRUE(connection.output_plan().disposition() == websocket_transport_disposition::keep_open);
    const auto response = drain(connection);
    EXPECT_TRUE(connection.output_plan().disposition() == websocket_transport_disposition::keep_open);
    EXPECT_TRUE(connection.liveness_mode() == websocket_liveness_mode::awaiting_peer_eof);
    server_input.append(response);
    const auto acknowledged = server.next_event();
    EXPECT_TRUE(acknowledged && acknowledged->close());
    // Bytes after the close handshake are discarded while waiting.
    EXPECT_TRUE(connection.feed("x") == websocket_feed_status::accepted);
    input.append(std::string(128 * 1024, 'x'));
    EXPECT_TRUE(!connection.next_event());
    EXPECT_TRUE(input.empty());
    EXPECT_LE(input.capacity(), websocket_retained_buffer_bytes);
    EXPECT_TRUE(connection.submit_frame(websocket_opcode::text, "late") == websocket_frame_submit_status::not_open);
    connection.notify_transport_eof();
    const auto end = connection.next_event();
    EXPECT_TRUE(end && end->transport_end());
    EXPECT_TRUE(connection.output_plan().disposition() == websocket_transport_disposition::end_transport);
    connection.commit_transport_end();
    EXPECT_TRUE(connection.feed("x") == websocket_feed_status::inactive);
    EXPECT_EQ(source.calls_, 2U);
    EXPECT_TRUE(pong.substr(2, 4) != response.substr(2, 4));
}

TEST(Ruvia, ws_public_client_waits_for_server_eof_after_initiating_close) {
    mask_source source;
    http_io_buffer input;
    websocket_protocol connection(input, {.role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &source});
    http_io_buffer server_input;
    websocket_protocol server(server_input);
    EXPECT_TRUE(connection.submit_close(websocket_close_status::normal_closure, "done") == websocket_close_submit_status::accepted);
    const auto request_bytes = drain(connection);
    server_input.append(request_bytes);
    const auto request = server.next_event();
    EXPECT_TRUE(request && request->close());
    const auto reply = drain(server);
    EXPECT_TRUE(server.output_plan().disposition() == websocket_transport_disposition::end_transport);

    // The server's Close reply, then bytes the client must ignore.
    input.append(reply);
    input.append(std::string_view("\x81\x01x", 3));
    const auto closed = connection.next_event();
    EXPECT_TRUE(closed && closed->close() && closed->close()->close_code() == websocket_close_status::normal_closure);
    const auto waiting = connection.output_plan();
    EXPECT_TRUE(waiting.frame_text().empty());
    EXPECT_TRUE(waiting.disposition() == websocket_transport_disposition::keep_open);
    EXPECT_TRUE(connection.liveness_mode() == websocket_liveness_mode::awaiting_peer_eof);
    EXPECT_TRUE(!connection.next_event());
    EXPECT_EQ(input.size(), std::size_t{0});
    connection.notify_transport_eof();
    const auto end = connection.next_event();
    EXPECT_TRUE(end && end->transport_end());
    EXPECT_TRUE(connection.output_plan().disposition() == websocket_transport_disposition::end_transport);
    connection.commit_transport_end();
    EXPECT_TRUE(connection.liveness_mode() == websocket_liveness_mode::inactive);
}

TEST(Ruvia, ws_public_normal_close_echoes_code_and_utf8_reason_in_both_roles) {
    constexpr websocket_compression compression{.enabled_ = true};
    const std::string reason = std::string(120, 'x') + "\xe2\x98\x83";
    for (const bool client_initiates : {false, true}) {
        SCOPED_TRACE(client_initiates);
        mask_source masks;
        websocket_protocol client_side({.compression_ = compression, .role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &masks});
        websocket_protocol server({.compression_ = compression});
        auto& initiator = client_initiates ? client_side : server;
        auto& responder = client_initiates ? server : client_side;
        const auto code = client_initiates ? websocket_close_status::normal_closure : websocket_close_status::going_away;

        ASSERT_EQ(initiator.submit_close(code, reason), websocket_close_submit_status::accepted);
        const auto request_wire = drain(initiator);
        ASSERT_EQ(request_wire.size(), client_initiates ? 131U : 127U);
        EXPECT_EQ(static_cast<unsigned char>(request_wire.front()), 0x88U);
        ASSERT_EQ(responder.feed(request_wire), websocket_feed_status::accepted);
        const auto request = responder.next_event();
        ASSERT_TRUE(request && request->close());
        EXPECT_EQ(request->close()->close_code(), code);
        EXPECT_EQ(request->close()->reason(), reason);
        EXPECT_EQ(responder.termination(), websocket_termination::peer_close);

        const auto reply_wire = drain(responder);
        ASSERT_EQ(reply_wire.size(), client_initiates ? 127U : 131U);
        EXPECT_EQ(static_cast<unsigned char>(reply_wire.front()), 0x88U);
        ASSERT_EQ(initiator.feed(reply_wire), websocket_feed_status::accepted);
        const auto reply = initiator.next_event();
        ASSERT_TRUE(reply && reply->close());
        EXPECT_EQ(reply->close()->close_code(), code);
        EXPECT_EQ(reply->close()->reason(), reason);
        EXPECT_EQ(initiator.termination(), websocket_termination::local_close);
        EXPECT_EQ(initiator.output_plan().size(), 0U);
        EXPECT_EQ(server.output_plan().disposition(), websocket_transport_disposition::end_transport);
        EXPECT_EQ(client_side.output_plan().disposition(), websocket_transport_disposition::keep_open);
        EXPECT_EQ(client_side.liveness_mode(), websocket_liveness_mode::awaiting_peer_eof);
    }
}

TEST(Ruvia, ws_public_normal_close_answers_empty_payload_with_empty_payload) {
    // RFC 6455 §7.1.5: 1005 is an observation, not a wire status.
    constexpr std::string_view unmasked_close("\x88\x00", 2);
    constexpr std::string_view masked_close("\x88\x80\x01\x23\x45\x67", 6);
    for (const auto role : {websocket_protocol_role::server, websocket_protocol_role::client}) {
        SCOPED_TRACE(static_cast<int>(role));
        const bool is_client = role == websocket_protocol_role::client;
        mask_source masks;
        websocket_protocol connection({.compression_ = {.enabled_ = true}, .role_ = role, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &masks});
        const auto incoming = is_client ? unmasked_close : masked_close;
        const auto split = incoming.size() - 1;
        ASSERT_EQ(connection.feed(incoming.substr(0, split)), websocket_feed_status::accepted);
        EXPECT_FALSE(connection.next_event());
        EXPECT_EQ(connection.output_plan().size(), 0U);

        ASSERT_EQ(connection.feed(incoming.substr(split)), websocket_feed_status::accepted);
        const auto event = connection.next_event();
        ASSERT_TRUE(event && event->close());
        EXPECT_EQ(event->close()->close_code(), std::nullopt);
        EXPECT_TRUE(event->close()->reason().empty());
        EXPECT_EQ(connection.termination(), websocket_termination::peer_close);
        EXPECT_EQ(drain(connection), is_client ? masked_close : unmasked_close);
    }
}

TEST(Ruvia, ws_public_normal_close_preserves_partially_written_output_when_closes_cross) {
    constexpr websocket_compression compression{.enabled_ = true};
    const std::string message(256, 'x');
    for (const bool client_has_pending_output : {false, true}) {
        SCOPED_TRACE(client_has_pending_output);
        mask_source masks;
        websocket_protocol client_side({.compression_ = compression, .role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &masks});
        websocket_protocol server({.compression_ = compression});
        auto& pending = client_has_pending_output ? client_side : server;
        auto& flushed = client_has_pending_output ? server : client_side;
        const auto pending_code = client_has_pending_output ? websocket_close_status::normal_closure : websocket_close_status::going_away;
        const auto flushed_code = client_has_pending_output ? websocket_close_status::going_away : websocket_close_status::normal_closure;

        ASSERT_EQ(pending.submit_frame(websocket_opcode::text, message), websocket_frame_submit_status::accepted);
        const auto message_size = pending.output_plan().size();
        ASSERT_EQ(pending.submit_close(pending_code, "pending"), websocket_close_submit_status::accepted);
        ASSERT_EQ(flushed.submit_close(flushed_code, "flushed"), websocket_close_submit_status::accepted);
        const std::string wire(pending.output_plan().frame_text());
        ASSERT_GT(wire.size(), message_size);
        EXPECT_EQ(static_cast<unsigned char>(wire.front()), 0xc1U);
        EXPECT_EQ(static_cast<unsigned char>(wire[message_size]), 0x88U);

        // The other Close can arrive while a preceding data frame is partially written.
        const std::string_view bytes(wire);
        ASSERT_EQ(flushed.feed(bytes.substr(0, 1)), websocket_feed_status::accepted);
        ASSERT_EQ(pending.consume_output(1), websocket_output_consume_status::pending);
        ASSERT_EQ(pending.feed(drain(flushed)), websocket_feed_status::accepted);
        const auto first = pending.next_event();
        ASSERT_TRUE(first && first->close());
        EXPECT_EQ(first->close()->close_code(), flushed_code);
        EXPECT_EQ(first->close()->reason(), "flushed");
        EXPECT_EQ(pending.termination(), websocket_termination::local_close);

        // The original queued Close still follows the data, with no extra echo.
        const auto plan = pending.output_plan();
        EXPECT_EQ(plan.frame_text(), bytes.substr(1));
        EXPECT_EQ(plan.disposition(), client_has_pending_output ? websocket_transport_disposition::keep_open : websocket_transport_disposition::end_transport);
        ASSERT_EQ(flushed.feed(drain(pending)), websocket_feed_status::accepted);
        const auto second = flushed.next_event();
        ASSERT_TRUE(second && second->close());
        EXPECT_EQ(second->close()->close_code(), pending_code);
        EXPECT_EQ(second->close()->reason(), "pending");
        EXPECT_EQ(flushed.termination(), websocket_termination::local_close);
        EXPECT_EQ(flushed.output_plan().size(), 0U);

        EXPECT_EQ(server.output_plan().size(), 0U);
        EXPECT_EQ(server.output_plan().disposition(), websocket_transport_disposition::end_transport);
        server.commit_transport_end();
        EXPECT_EQ(client_side.liveness_mode(), websocket_liveness_mode::awaiting_peer_eof);
        EXPECT_EQ(client_side.output_plan().disposition(), websocket_transport_disposition::keep_open);
        client_side.notify_transport_eof();
        const auto end = client_side.next_event();
        ASSERT_TRUE(end && end->transport_end());
        EXPECT_EQ(client_side.termination(), websocket_termination::local_close);
    }
}

TEST(Ruvia, ws_local_close_suppresses_in_flight_fragmented_message_but_answers_ping) {
    constexpr websocket_compression compression{.enabled_ = true};
    for (const bool client_initiates : {false, true}) {
        SCOPED_TRACE(client_initiates);
        mask_source masks;
        websocket_protocol client_side({.compression_ = compression, .role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &masks});
        websocket_protocol server({.compression_ = compression});
        auto& initiator = client_initiates ? client_side : server;
        auto& responder = client_initiates ? server : client_side;

        ASSERT_EQ(responder.submit_frame(websocket_opcode::text, "first fragment", {.final_ = false}), websocket_frame_submit_status::accepted);
        ASSERT_EQ(initiator.feed(drain(responder)), websocket_feed_status::accepted);
        ASSERT_FALSE(initiator.next_event());
        ASSERT_TRUE(initiator.message_pending());

        ASSERT_EQ(initiator.submit_close(websocket_close_status::normal_closure, "done"), websocket_close_submit_status::accepted);
        const auto close_wire = drain(initiator);

        // The responder has not yet received the Close. Its final fragment and
        // Ping may cross the Close in flight, but only the Ping reaches the caller.
        ASSERT_EQ(responder.submit_frame(websocket_opcode::text, "last fragment"), websocket_frame_submit_status::accepted);
        ASSERT_EQ(responder.submit_frame(websocket_opcode::ping, "still here"), websocket_frame_submit_status::accepted);
        ASSERT_EQ(initiator.feed(drain(responder)), websocket_feed_status::accepted);
        const auto ping = initiator.next_event();
        ASSERT_TRUE(ping && ping->ping());
        EXPECT_EQ(ping->ping()->text(), "still here");
        EXPECT_FALSE(initiator.message_pending());
        const auto pong_wire = drain(initiator);
        ASSERT_FALSE(pong_wire.empty());
        EXPECT_EQ(static_cast<unsigned char>(pong_wire.front()), 0x8aU);

        ASSERT_EQ(responder.feed(close_wire), websocket_feed_status::accepted);
        const auto request = responder.next_event();
        ASSERT_TRUE(request && request->close());
        ASSERT_EQ(initiator.feed(drain(responder)), websocket_feed_status::accepted);
        const auto reply = initiator.next_event();
        ASSERT_TRUE(reply && reply->close());
        EXPECT_EQ(reply->close()->close_code(), websocket_close_status::normal_closure);
        EXPECT_EQ(reply->close()->reason(), "done");
        EXPECT_EQ(initiator.termination(), websocket_termination::local_close);
        EXPECT_EQ(initiator.output_plan().size(), 0U);
        EXPECT_EQ(server.output_plan().disposition(), websocket_transport_disposition::end_transport);
        EXPECT_EQ(client_side.liveness_mode(), websocket_liveness_mode::awaiting_peer_eof);
    }
}

TEST(Ruvia, ws_public_close_status_and_ping_precede_buffered_eof) {
    mask_source masks;
    http_io_buffer input;
    auto connection = client(input, masks);
    websocket_protocol server;

    ASSERT_EQ(connection.submit_close(websocket_close_status::normal_closure, "done"), websocket_close_submit_status::accepted);
    ASSERT_EQ(server.feed(drain(connection)), websocket_feed_status::accepted);
    // Ping and a simultaneous Close with the server's own status and reason.
    ASSERT_EQ(server.submit_frame(websocket_opcode::ping, "p"), websocket_frame_submit_status::accepted);
    ASSERT_EQ(server.submit_close(websocket_close_code(4001), "server done"), websocket_close_submit_status::accepted);
    const auto request = server.next_event();
    ASSERT_TRUE(request && request->close());
    const auto wire = drain(server);
    ASSERT_EQ(server.output_plan().disposition(), websocket_transport_disposition::end_transport);
    server.commit_transport_end();

    // A driver can receive the final bytes and then EOF before polling either event.
    input.append(std::string_view(wire).substr(0, 1));
    ASSERT_FALSE(connection.next_event());
    input.append(std::string_view(wire).substr(1));
    connection.notify_transport_eof();

    const auto ping = connection.next_event();
    ASSERT_TRUE(ping && ping->ping());
    EXPECT_EQ(ping->ping()->text(), "p");
    EXPECT_EQ(connection.output_plan().size(), 0U);
    const auto close = connection.next_event();
    ASSERT_TRUE(close && close->close());
    EXPECT_EQ(close->close()->close_code(), websocket_close_code(4001));
    EXPECT_EQ(close->close()->reason(), "server done");
    EXPECT_EQ(connection.termination(), websocket_termination::local_close);
    const auto end = connection.next_event();
    ASSERT_TRUE(end && end->transport_end());
    EXPECT_EQ(connection.output_plan().disposition(), websocket_transport_disposition::end_transport);
}

TEST(Ruvia, ws_public_fragmented_message_and_ping_precede_buffered_eof) {
    mask_source masks;
    http_io_buffer input;
    auto connection = client(input, masks);
    websocket_protocol server;
    ASSERT_EQ(server.submit_frame(websocket_opcode::text, "part ", {.final_ = false}), websocket_frame_submit_status::accepted);
    ASSERT_EQ(server.submit_frame(websocket_opcode::ping, "p"), websocket_frame_submit_status::accepted);
    ASSERT_EQ(server.submit_frame(websocket_opcode::text, "two"), websocket_frame_submit_status::accepted);
    ASSERT_EQ(connection.feed(drain(server)), websocket_feed_status::accepted);
    connection.notify_transport_eof();

    const auto ping = connection.next_event();
    ASSERT_TRUE(ping && ping->ping());
    EXPECT_EQ(ping->ping()->text(), "p");
    const auto message = connection.next_event();
    ASSERT_TRUE(message && message->message());
    EXPECT_EQ(message->message()->text(), "part two");
    const auto end = connection.next_event();
    ASSERT_TRUE(end && end->transport_end());
    EXPECT_EQ(connection.termination(), websocket_termination::eof);
}

// A borrowed payload is a distinct parameter form: it never binds an owning
// temporary, and a plain string never borrows implicitly.
static_assert(!std::is_constructible_v<websocket_borrowed_payload, std::string>);
static_assert(std::is_constructible_v<websocket_borrowed_payload, const std::string&>);
static_assert(!std::is_convertible_v<std::string_view, websocket_borrowed_payload>);

// RFC 6455 section 5.4: one entry sends whole messages and fragments; a frame
// is the final fragment of its message.
TEST(Ruvia, ws_public_submit_frame_sends_fragments_and_whole_messages) {
    http_io_buffer input;
    websocket_protocol sender(input);
    EXPECT_EQ(sender.submit_frame(websocket_opcode::text, "ab", {.final_ = false}), websocket_frame_submit_status::accepted);
    EXPECT_EQ(sender.submit_frame(websocket_opcode::binary, "x"), websocket_frame_submit_status::message_in_progress);
    // Control frames are never fragmented (section 5.5) and may interleave.
    EXPECT_EQ(sender.submit_frame(websocket_opcode::ping, "p", {.final_ = false}), websocket_frame_submit_status::invalid_opcode);
    EXPECT_EQ(sender.submit_frame(websocket_opcode::ping, "p"), websocket_frame_submit_status::accepted);
    EXPECT_EQ(sender.submit_frame(websocket_opcode::text, "\xC3", {.final_ = false}), websocket_frame_submit_status::accepted);
    const std::string tail(
        "\xA9"
        "cd");
    EXPECT_EQ(sender.submit_frame(websocket_opcode::text, websocket_borrowed_payload(tail)), websocket_frame_submit_status::accepted);
    EXPECT_EQ(sender.output_plan().borrowed_payload_text(), tail);
    // The next frame copies the borrowed payload ahead of itself.
    EXPECT_EQ(sender.submit_frame(websocket_opcode::binary, "z"), websocket_frame_submit_status::accepted);
    EXPECT_TRUE(sender.output_plan().borrowed_payload_text().empty());
    const std::string_view expected(
        "\x01\x02"
        "ab"
        "\x89\x01"
        "p"
        "\x00\x01"
        "\xC3"
        "\x80\x03"
        "\xA9"
        "cd"
        "\x82\x01"
        "z",
        18);
    const auto wire = drain(sender);
    EXPECT_EQ(std::string_view(wire), expected);

    mask_source source;
    http_io_buffer client_input;
    auto receiver = client(client_input, source);
    client_input.append(wire);
    const auto ping = receiver.next_event();
    EXPECT_TRUE(ping && ping->ping() && ping->ping()->text() == "p");
    const auto text = receiver.next_event();
    EXPECT_TRUE(text && text->message() &&
        text->message()->text() ==
            "ab\xC3\xA9"
            "cd");
    const auto binary = receiver.next_event();
    EXPECT_TRUE(binary && binary->message() && binary->message()->text() == "z");
}

TEST(Ruvia, ws_utf8_scalar_spans_fragments_and_empty_frames_in_both_directions) {
    for (const bool masked : {false, true}) {
        SCOPED_TRACE(masked);
        mask_source masks;
        websocket_protocol client_side({.role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &masks});
        websocket_protocol server;
        auto& sender = masked ? client_side : server;
        auto& receiver = masked ? server : client_side;
        const auto transfer = [&](unsigned first_byte, std::size_t payload_size) {
            const auto wire = drain(sender);
            ASSERT_EQ(wire.size(), 2U + (masked ? 4U : 0U) + payload_size);
            EXPECT_EQ(static_cast<unsigned char>(wire[0]), first_byte);
            EXPECT_EQ(static_cast<unsigned char>(wire[1]), (masked ? 0x80U : 0U) | payload_size);
            // A masked empty frame still needs all four mask-key bytes.
            ASSERT_EQ(receiver.feed(std::string_view(wire).substr(0, wire.size() - 1)), websocket_feed_status::accepted);
            EXPECT_FALSE(receiver.next_event());
            ASSERT_EQ(receiver.feed(std::string_view(wire).substr(wire.size() - 1)), websocket_feed_status::accepted);
        };

        for (const auto opcode : {websocket_opcode::text, websocket_opcode::binary}) {
            ASSERT_EQ(sender.submit_frame(opcode, std::string_view{}), websocket_frame_submit_status::accepted);
            ASSERT_NO_FATAL_FAILURE(transfer(0x80U | static_cast<unsigned>(opcode), 0));
            const auto empty = receiver.next_event();
            ASSERT_TRUE(empty && empty->message());
            EXPECT_EQ(empty->message()->opcode(), opcode);
            EXPECT_TRUE(empty->message()->text().empty());
        }

        ASSERT_EQ(sender.submit_frame(websocket_opcode::text, std::string_view{}, {.final_ = false}), websocket_frame_submit_status::accepted);
        ASSERT_NO_FATAL_FAILURE(transfer(0x01, 0));
        EXPECT_FALSE(receiver.next_event());
        EXPECT_TRUE(receiver.message_pending());
        ASSERT_EQ(sender.submit_frame(websocket_opcode::text, std::string_view{}), websocket_frame_submit_status::accepted);
        ASSERT_NO_FATAL_FAILURE(transfer(0x80, 0));
        const auto empty = receiver.next_event();
        ASSERT_TRUE(empty && empty->message());
        EXPECT_TRUE(empty->message()->is_text());
        EXPECT_TRUE(empty->message()->text().empty());
        EXPECT_FALSE(receiver.message_pending());

        ASSERT_EQ(sender.submit_frame(websocket_opcode::text, "\xF0", {.final_ = false}), websocket_frame_submit_status::accepted);
        ASSERT_NO_FATAL_FAILURE(transfer(0x01, 1));
        EXPECT_FALSE(receiver.next_event());
        ASSERT_EQ(sender.submit_frame(websocket_opcode::ping, "p"), websocket_frame_submit_status::accepted);
        ASSERT_NO_FATAL_FAILURE(transfer(0x89, 1));
        const auto ping = receiver.next_event();
        ASSERT_TRUE(ping && ping->ping());
        EXPECT_EQ(ping->ping()->text(), "p");
        EXPECT_TRUE(receiver.message_pending());
        const auto pong_wire = drain(receiver);
        ASSERT_GE(pong_wire.size(), 2U);
        EXPECT_EQ(static_cast<unsigned char>(pong_wire[1]), masked ? 0x01U : 0x81U);
        ASSERT_EQ(sender.feed(pong_wire), websocket_feed_status::accepted);
        const auto pong = sender.next_event();
        ASSERT_TRUE(pong && pong->pong());
        EXPECT_EQ(pong->pong()->text(), "p");

        for (const auto part : {std::string_view("\x9F"), std::string_view{}, std::string_view("\x99")}) {
            ASSERT_EQ(sender.submit_frame(websocket_opcode::text, part, {.final_ = false}), websocket_frame_submit_status::accepted);
            ASSERT_NO_FATAL_FAILURE(transfer(0x00, part.size()));
            EXPECT_FALSE(receiver.next_event());
        }
        ASSERT_EQ(sender.submit_frame(websocket_opcode::pong, "q"), websocket_frame_submit_status::accepted);
        ASSERT_NO_FATAL_FAILURE(transfer(0x8A, 1));
        const auto unsolicited = receiver.next_event();
        ASSERT_TRUE(unsolicited && unsolicited->pong());
        EXPECT_EQ(unsolicited->pong()->text(), "q");
        EXPECT_EQ(receiver.output_plan().size(), 0U);
        ASSERT_EQ(sender.submit_frame(websocket_opcode::text, "\x82"), websocket_frame_submit_status::accepted);
        ASSERT_NO_FATAL_FAILURE(transfer(0x80, 1));
        const auto text = receiver.next_event();
        ASSERT_TRUE(text && text->message());
        EXPECT_TRUE(text->message()->is_text());
        EXPECT_EQ(text->message()->text(), "\xF0\x9F\x99\x82");
        EXPECT_FALSE(receiver.message_pending());
        EXPECT_FALSE(receiver.next_event());
    }
}

TEST(Ruvia, ws_bidirectional_fragmented_utf8_survives_pings_and_clean_close) {
    constexpr std::string_view initiator_text = "caf\xc3\xa9";
    constexpr std::string_view responder_text = "hello \xf0\x9f\x99\x82";
    constexpr std::string_view reason = "termin\xc3\xa9 \xe2\x98\x83";
    constexpr auto code = websocket_close_status::normal_closure;
    for (const bool client_initiates : {false, true}) {
        SCOPED_TRACE(client_initiates);
        mask_source masks;
        websocket_protocol client_side({.role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &masks});
        websocket_protocol server;
        auto& initiator = client_initiates ? client_side : server;
        auto& responder = client_initiates ? server : client_side;

        // RFC 6455 §§5.4, 5.6: both directions have a partial scalar when
        // control traffic crosses; neither message depends on the other.
        constexpr std::size_t initiator_split = 4;
        constexpr std::size_t responder_split = 8;
        ASSERT_EQ(initiator.submit_frame(websocket_opcode::text, initiator_text.substr(0, initiator_split), {.final_ = false}), websocket_frame_submit_status::accepted);
        ASSERT_EQ(responder.submit_frame(websocket_opcode::text, responder_text.substr(0, responder_split), {.final_ = false}), websocket_frame_submit_status::accepted);
        ASSERT_EQ(initiator.submit_frame(websocket_opcode::ping, "request"), websocket_frame_submit_status::accepted);
        ASSERT_EQ(responder.submit_frame(websocket_opcode::ping, "response"), websocket_frame_submit_status::accepted);
        ASSERT_EQ(responder.feed(drain(initiator)), websocket_feed_status::accepted);
        ASSERT_EQ(initiator.feed(drain(responder)), websocket_feed_status::accepted);

        const auto request_ping = responder.next_event();
        ASSERT_TRUE(request_ping && request_ping->ping());
        EXPECT_EQ(request_ping->ping()->text(), "request");
        const auto response_ping = initiator.next_event();
        ASSERT_TRUE(response_ping && response_ping->ping());
        EXPECT_EQ(response_ping->ping()->text(), "response");
        ASSERT_EQ(initiator.feed(drain(responder)), websocket_feed_status::accepted);
        ASSERT_EQ(responder.feed(drain(initiator)), websocket_feed_status::accepted);

        const auto request_pong = initiator.next_event();
        ASSERT_TRUE(request_pong && request_pong->pong());
        EXPECT_EQ(request_pong->pong()->text(), "request");
        const auto response_pong = responder.next_event();
        ASSERT_TRUE(response_pong && response_pong->pong());
        EXPECT_EQ(response_pong->pong()->text(), "response");
        EXPECT_TRUE(initiator.message_pending());
        EXPECT_TRUE(responder.message_pending());

        ASSERT_EQ(responder.submit_frame(websocket_opcode::text, responder_text.substr(responder_split)), websocket_frame_submit_status::accepted);
        ASSERT_EQ(initiator.feed(drain(responder)), websocket_feed_status::accepted);
        const auto response_message = initiator.next_event();
        ASSERT_TRUE(response_message && response_message->message() && response_message->message()->is_text());
        EXPECT_EQ(response_message->message()->text(), responder_text);
        EXPECT_FALSE(initiator.message_pending());
        EXPECT_TRUE(responder.message_pending());

        // Feed a final continuation and a Close together: the completed text
        // must be delivered before the Close, with its own payload intact.
        ASSERT_EQ(initiator.submit_frame(websocket_opcode::text, initiator_text.substr(initiator_split)), websocket_frame_submit_status::accepted);
        ASSERT_EQ(initiator.submit_close(code, reason), websocket_close_submit_status::accepted);
        ASSERT_EQ(responder.feed(drain(initiator)), websocket_feed_status::accepted);
        const auto request_message = responder.next_event();
        ASSERT_TRUE(request_message && request_message->message() && request_message->message()->is_text());
        EXPECT_EQ(request_message->message()->text(), initiator_text);
        const auto close_request = responder.next_event();
        ASSERT_TRUE(close_request && close_request->close());
        EXPECT_EQ(close_request->close()->close_code(), code);
        EXPECT_EQ(close_request->close()->reason(), reason);
        EXPECT_FALSE(responder.message_pending());

        ASSERT_EQ(initiator.feed(drain(responder)), websocket_feed_status::accepted);
        const auto close_reply = initiator.next_event();
        ASSERT_TRUE(close_reply && close_reply->close());
        EXPECT_EQ(close_reply->close()->close_code(), code);
        EXPECT_EQ(close_reply->close()->reason(), reason);
        EXPECT_EQ(initiator.termination(), websocket_termination::local_close);
        EXPECT_EQ(responder.termination(), websocket_termination::peer_close);
        ASSERT_EQ(server.output_plan().disposition(), websocket_transport_disposition::end_transport);
        EXPECT_EQ(client_side.output_plan().disposition(), websocket_transport_disposition::keep_open);
        EXPECT_EQ(client_side.liveness_mode(), websocket_liveness_mode::awaiting_peer_eof);
        server.commit_transport_end();
        client_side.notify_transport_eof();
        const auto end = client_side.next_event();
        ASSERT_TRUE(end && end->transport_end());
        ASSERT_EQ(client_side.output_plan().disposition(), websocket_transport_disposition::end_transport);
        client_side.commit_transport_end();
        EXPECT_EQ(server.liveness_mode(), websocket_liveness_mode::inactive);
        EXPECT_EQ(client_side.liveness_mode(), websocket_liveness_mode::inactive);
    }
}

TEST(Ruvia, ws_public_client_rejects_masked_server_frame) {
    mask_source source;
    http_io_buffer invalid_server_input;
    auto invalid_server = client(invalid_server_input, source);
    EXPECT_TRUE(invalid_server.submit_frame(websocket_opcode::text, "bad") == websocket_frame_submit_status::accepted);
    const auto masked = drain(invalid_server);
    http_io_buffer receiver_input;
    auto receiver = client(receiver_input, source);
    receiver_input.append(masked);
    const auto error = receiver.next_event();
    EXPECT_TRUE(error && error->protocol_error() && error->protocol_error()->close_code() == websocket_close_code(1002));
}

TEST(Ruvia, ws_public_client_requires_entropy_and_handles_transport_end) {
    EXPECT_TRUE(ruvia::test::throws_on([] {
        http_io_buffer input;
        websocket_protocol connection(input, {.role_ = websocket_protocol_role::client});
    }));
    EXPECT_TRUE(ruvia::test::throws_on([] {
        http_io_buffer input;
        websocket_protocol connection(input, {.role_ = static_cast<websocket_protocol_role>(255)});
    }));
    mask_source source;
    http_io_buffer input;
    auto connection = client(input, source);
    source.fail_ = true;
    EXPECT_TRUE(ruvia::test::throws_on([&] {
        (void)connection.submit_frame(websocket_opcode::binary, "x");
    }));
    EXPECT_TRUE(connection.output_plan().frame_text().empty());
    EXPECT_TRUE(connection.abort() == websocket_abort_disposition::abort_transport);
    EXPECT_TRUE(connection.abort() == websocket_abort_disposition::no_transport_action);
    http_io_buffer eof_input;
    auto eof = client(eof_input, source);
    eof.notify_transport_eof();
    const auto event = eof.next_event();
    EXPECT_TRUE(event && event->transport_end());
    eof.commit_transport_end();
    EXPECT_TRUE(eof.liveness_mode() == websocket_liveness_mode::inactive);
}

TEST(Ruvia, ws_public_ping_and_unsolicited_pong_preserve_queued_messages_and_wire_totals) {
    constexpr std::string_view first_text = "first";
    constexpr std::string_view second_text = "second";
    constexpr std::string_view prior_text = "prior";
    constexpr std::string_view queued_text = "queued";
    constexpr std::string_view unsolicited_payload{"\x93\x00", 2};
    constexpr std::string_view ping_payload{"\xff\x00\x81\x2c\xfe", 5};

    for (const bool client_initiates : {false, true}) {
        SCOPED_TRACE(client_initiates);
        mask_source masks;
        websocket_protocol client_side({.role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &masks});
        websocket_protocol server;
        auto& initiator = client_initiates ? client_side : server;
        auto& responder = client_initiates ? server : client_side;
        const auto initiator_header = client_initiates ? 6U : 2U;
        const auto responder_header = client_initiates ? 2U : 6U;
        const auto sent_base = responder_header + prior_text.size();

        ASSERT_EQ(responder.submit_frame(websocket_opcode::text, prior_text), websocket_frame_submit_status::accepted);
        ASSERT_EQ(initiator.feed(drain(responder)), websocket_feed_status::accepted);
        const auto prior = initiator.next_event();
        ASSERT_TRUE(prior && prior->message() && prior->message()->is_text());
        EXPECT_EQ(prior->message()->text(), prior_text);
        EXPECT_EQ(responder.bytes_sent(), sent_base);
        EXPECT_EQ(initiator.bytes_received(), sent_base);

        ASSERT_EQ(responder.submit_frame(websocket_opcode::text, queued_text), websocket_frame_submit_status::accepted);
        const auto queued_size = responder_header + queued_text.size();
        ASSERT_EQ(initiator.submit_frame(websocket_opcode::text, first_text), websocket_frame_submit_status::accepted);
        ASSERT_EQ(initiator.submit_frame(websocket_opcode::pong, unsolicited_payload), websocket_frame_submit_status::accepted);
        ASSERT_EQ(initiator.submit_frame(websocket_opcode::text, second_text), websocket_frame_submit_status::accepted);
        ASSERT_EQ(initiator.submit_frame(websocket_opcode::ping, ping_payload), websocket_frame_submit_status::accepted);
        const auto input = drain(initiator);
        const auto receive_base = 3 * initiator_header + first_text.size() + unsolicited_payload.size() + second_text.size();
        ASSERT_EQ(input.size(), receive_base + initiator_header + ping_payload.size());
        ASSERT_EQ(responder.feed(std::string_view(input).substr(0, input.size() - 1)), websocket_feed_status::accepted);

        const auto first = responder.next_event();
        ASSERT_TRUE(first && first->message() && first->message()->is_text());
        EXPECT_EQ(first->message()->text(), first_text);
        EXPECT_EQ(responder.bytes_received(), initiator_header + first_text.size());
        const auto unsolicited = responder.next_event();
        ASSERT_TRUE(unsolicited && unsolicited->pong());
        EXPECT_EQ(unsolicited->pong()->text(), unsolicited_payload);
        EXPECT_EQ(responder.bytes_received(), 2 * initiator_header + first_text.size() + unsolicited_payload.size());
        // RFC 6455 §5.5.3: an unsolicited Pong gets no response.
        EXPECT_EQ(responder.output_plan().size(), queued_size);
        const auto second = responder.next_event();
        ASSERT_TRUE(second && second->message() && second->message()->is_text());
        EXPECT_EQ(second->message()->text(), second_text);
        EXPECT_FALSE(responder.next_event());
        EXPECT_EQ(responder.bytes_received(), receive_base);
        EXPECT_EQ(responder.output_plan().size(), queued_size);

        ASSERT_EQ(responder.feed(std::string_view(input).substr(input.size() - 1)), websocket_feed_status::accepted);
        const auto ping = responder.next_event();
        ASSERT_TRUE(ping && ping->ping());
        EXPECT_EQ(ping->ping()->text(), ping_payload);
        EXPECT_EQ(responder.bytes_received(), input.size());
        EXPECT_EQ(responder.bytes_sent(), sent_base);

        const auto reply = drain(responder);
        ASSERT_EQ(reply.size(), queued_size + responder_header + ping_payload.size());
        EXPECT_EQ(static_cast<unsigned char>(reply[queued_size]), 0x8aU);
        EXPECT_EQ(static_cast<unsigned char>(reply[queued_size + 1]), (client_initiates ? 0U : 0x80U) | ping_payload.size());
        EXPECT_EQ(responder.bytes_sent(), sent_base + reply.size());
        ASSERT_EQ(initiator.feed(reply), websocket_feed_status::accepted);
        const auto queued = initiator.next_event();
        ASSERT_TRUE(queued && queued->message() && queued->message()->is_text());
        EXPECT_EQ(queued->message()->text(), queued_text);
        EXPECT_EQ(initiator.bytes_received(), sent_base + queued_size);
        const auto pong = initiator.next_event();
        ASSERT_TRUE(pong && pong->pong());
        EXPECT_EQ(pong->pong()->text(), ping_payload);
        EXPECT_EQ(initiator.bytes_received(), sent_base + reply.size());
        EXPECT_FALSE(initiator.next_event());
        EXPECT_EQ(initiator.output_plan().size(), 0U);
    }
}

TEST(Ruvia, ws_public_wire_bytes_count_whole_frames_and_close_roles_fix_termination) {
    mask_source source;
    http_io_buffer client_input;
    auto client_side = client(client_input, source);
    http_io_buffer server_input;
    websocket_protocol server(server_input);
    EXPECT_TRUE(client_side.termination() == websocket_termination::none);
    EXPECT_TRUE(server.termination() == websocket_termination::none);

    // Masked text "hello": 2-byte header, 4-byte mask key and 5 payload bytes.
    EXPECT_TRUE(client_side.submit_frame(websocket_opcode::text, "hello") == websocket_frame_submit_status::accepted);
    EXPECT_EQ(client_side.bytes_sent(), 0U);
    const auto text = drain(client_side);
    EXPECT_EQ(text.size(), 11U);
    EXPECT_EQ(client_side.bytes_sent(), 11U);
    // A frame counts once it is parsed whole.
    server_input.append(std::string_view(text).substr(0, 4));
    EXPECT_TRUE(!server.next_event());
    EXPECT_EQ(server.bytes_received(), 0U);
    server_input.append(std::string_view(text).substr(4));
    const auto message = server.next_event();
    EXPECT_TRUE(message && message->message() && message->message()->text() == "hello");
    EXPECT_EQ(server.bytes_received(), 11U);

    // Ping "abc" (5 bytes) and the client's automatic masked Pong (9 bytes).
    EXPECT_TRUE(server.submit_frame(websocket_opcode::ping, "abc") == websocket_frame_submit_status::accepted);
    client_input.append(drain(server));
    const auto ping = client_side.next_event();
    EXPECT_TRUE(ping && ping->ping());
    server_input.append(drain(client_side));
    const auto pong = server.next_event();
    EXPECT_TRUE(pong && pong->pong() && pong->pong()->text() == "abc");

    // Client-initiated Close 1000 (8 bytes), then the server echo (4 bytes).
    EXPECT_TRUE(client_side.submit_close(websocket_close_status::normal_closure, {}) == websocket_close_submit_status::accepted);
    server_input.append(drain(client_side));
    const auto close = server.next_event();
    EXPECT_TRUE(close && close->close() && close->close()->close_code() == websocket_close_status::normal_closure);
    EXPECT_TRUE(server.termination() == websocket_termination::peer_close);
    EXPECT_TRUE(client_side.termination() == websocket_termination::none);
    client_input.append(drain(server));
    const auto echoed = client_side.next_event();
    EXPECT_TRUE(echoed && echoed->close());
    EXPECT_TRUE(client_side.termination() == websocket_termination::local_close);

    EXPECT_EQ(client_side.bytes_sent(), 11U + 9U + 8U);
    EXPECT_EQ(server.bytes_received(), client_side.bytes_sent());
    EXPECT_EQ(server.bytes_sent(), 5U + 4U);
    EXPECT_EQ(client_side.bytes_received(), server.bytes_sent());

    // The first cause survives the transport end and any later abort.
    server.commit_transport_end();
    EXPECT_TRUE(server.abort(websocket_termination::io_error) == websocket_abort_disposition::no_transport_action);
    EXPECT_TRUE(server.termination() == websocket_termination::peer_close);
    client_side.notify_transport_eof();
    EXPECT_TRUE(client_side.abort(websocket_termination::timeout) == websocket_abort_disposition::abort_transport);
    EXPECT_TRUE(client_side.termination() == websocket_termination::local_close);
}

TEST(Ruvia, ws_public_termination_reports_the_first_failure_cause) {
    // An unmasked client frame fails as 1002 and is not counted as received.
    http_io_buffer unmasked_input;
    websocket_protocol unmasked(unmasked_input);
    unmasked_input.append(std::string_view("\x81\x01x", 3));
    const auto unmasked_error = unmasked.next_event();
    EXPECT_TRUE(unmasked_error && unmasked_error->protocol_error());
    EXPECT_TRUE(unmasked.termination() == websocket_termination::protocol_error);
    EXPECT_EQ(unmasked.bytes_received(), 0U);
    unmasked.notify_transport_eof();
    EXPECT_TRUE(unmasked.termination() == websocket_termination::protocol_error);

    mask_source source;
    http_io_buffer utf8_input;
    auto utf8 = client(utf8_input, source);
    utf8_input.append(std::string_view("\x81\x01\xff", 3));
    const auto utf8_error = utf8.next_event();
    EXPECT_TRUE(utf8_error && utf8_error->protocol_error() && utf8_error->protocol_error()->close_code() == websocket_close_code(1007));
    EXPECT_TRUE(utf8.termination() == websocket_termination::invalid_payload_data);

    http_io_buffer limited_input;
    auto limited = client(limited_input, source, protocol_byte_limit::limited(2));
    limited_input.append(
        std::string_view("\x82\x03"
                         "abc",
            5));
    const auto large = limited.next_event();
    EXPECT_TRUE(large && large->protocol_error() && large->protocol_error()->close_code() == websocket_close_code(1009));
    EXPECT_TRUE(limited.termination() == websocket_termination::message_too_large);

    http_io_buffer eof_input;
    auto eof = client(eof_input, source);
    eof.notify_transport_eof();
    EXPECT_TRUE(eof.termination() == websocket_termination::eof);
    (void)eof.abort(websocket_termination::timeout);
    EXPECT_TRUE(eof.termination() == websocket_termination::eof);

    for (const auto cause : {websocket_termination::none, websocket_termination::aborted, websocket_termination::timeout, websocket_termination::io_error}) {
        http_io_buffer input;
        websocket_protocol connection(input);
        EXPECT_TRUE(connection.abort(cause) == websocket_abort_disposition::abort_transport);
        connection.notify_transport_eof();
        EXPECT_TRUE(connection.termination() == (cause == websocket_termination::none ? websocket_termination::aborted : cause));
    }
}

TEST(Ruvia, ws_deflated_payload_must_be_utf8_only_for_text) {
    const websocket_compression compression{.enabled_ = true};
    websocket_protocol sender({.compression_ = compression});
    const std::string payload(128, '\xff');
    ASSERT_EQ(sender.submit_frame(websocket_opcode::binary, payload), websocket_frame_submit_status::accepted);
    auto wire = drain(sender);
    ASSERT_FALSE(wire.empty());
    ASSERT_EQ(static_cast<unsigned char>(wire.front()), 0xC2U);

    websocket_protocol binary({.compression_ = compression, .role_ = websocket_protocol_role::client, .mask_key_generator_ = &zero_mask});
    ASSERT_EQ(binary.feed(wire), websocket_feed_status::accepted);
    const auto event = binary.next_event();
    ASSERT_TRUE(event && event->message());
    EXPECT_EQ(event->message()->opcode(), websocket_opcode::binary);
    EXPECT_EQ(event->message()->text(), payload);

    // Use the same deflate stream with a text frame's opcode.
    wire.front() = static_cast<char>(0xC1U);
    websocket_protocol text({.compression_ = compression, .role_ = websocket_protocol_role::client, .mask_key_generator_ = &zero_mask});
    ASSERT_EQ(text.feed(wire), websocket_feed_status::accepted);
    const auto failure = text.next_event();
    ASSERT_TRUE(failure && failure->protocol_error());
    EXPECT_EQ(failure->protocol_error()->close_code(), websocket_close_code(1007));
    EXPECT_EQ(text.termination(), websocket_termination::invalid_payload_data);
}

TEST(Ruvia, ws_public_wire_bytes_count_deflated_payloads) {
    mask_source source;
    const websocket_compression compression{.enabled_ = true};
    http_io_buffer server_input;
    websocket_protocol server(server_input, {.compression_ = compression});
    http_io_buffer client_input;
    websocket_protocol client_side(client_input, {.compression_ = compression, .role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &source});
    const std::string payload_value(4096, 'x');
    EXPECT_TRUE(server.submit_frame(websocket_opcode::text, payload_value) == websocket_frame_submit_status::accepted);
    const auto wire = drain(server);
    EXPECT_TRUE(wire.size() < payload_value.size());
    EXPECT_EQ(server.bytes_sent(), wire.size());
    client_input.append(wire);
    const auto message = client_side.next_event();
    EXPECT_TRUE(message && message->message() && message->message()->text() == payload_value);
    EXPECT_EQ(client_side.bytes_received(), wire.size());
}

TEST(Ruvia, ws_default_message_limit_rejects_oversized_declared_frame_before_payload) {
    // A masked binary frame declaring 16 MiB + 1 bytes requires no payload to
    // establish that it cannot fit the finite default message policy.
    const std::string header_value("\x82\xff\x00\x00\x00\x00\x01\x00\x00\x01\x00\x00\x00\x00", 14);
    websocket_protocol connection;
    EXPECT_TRUE(connection.feed(header_value) == websocket_feed_status::accepted);
    const auto event = connection.next_event();
    EXPECT_TRUE(event && event->protocol_error());
    EXPECT_EQ(event->protocol_error()->close_code(), websocket_close_code(1009));
    http_io_buffer input;
    input.append(header_value);
    websocket_protocol protocol(input);
    const auto borrowed_event = protocol.next_event();
    EXPECT_TRUE(borrowed_event && borrowed_event->protocol_error());
    EXPECT_EQ(borrowed_event->protocol_error()->close_code(), websocket_close_code(1009));
}

TEST(Ruvia, ws_owned_input_bound_excludes_parsed_prefix) {
    websocket_protocol connection({.max_buffered_input_bytes_ = 32});
    const std::string ping("\x89\x81\x00\x00\x00\x00p", 7);
    std::string binary("\x82\x94\x00\x00\x00\x00", 6);
    binary.append(20, 'b');
    const auto first_chunk = ping + binary.substr(0, 10);
    EXPECT_TRUE(connection.feed(first_chunk) == websocket_feed_status::accepted);
    const auto ping_event = connection.next_event();
    EXPECT_TRUE(ping_event && ping_event->ping());
    (void)connection.consume_output(connection.output_plan().frame_text().size());
    EXPECT_TRUE(!connection.next_event());
    // 16 pending + 10 buffered frame bytes fit the 32-byte bound once the
    // already-delivered Ping no longer occupies the buffer.
    EXPECT_TRUE(connection.feed(std::string_view(binary).substr(10)) == websocket_feed_status::accepted);
    const auto message_event = connection.next_event();
    EXPECT_TRUE(message_event && message_event->message());
    if (message_event && message_event->message()) {
        EXPECT_EQ(message_event->message()->text(), std::string(20, 'b'));
    }
}

TEST(Ruvia, ws_owned_input_accepts_message_payload_during_compaction) {
    for (const bool following_frame : {false, true}) {
        const std::string nested_frame("\x82\x01x", 3);
        std::string wire("\x82\x03", 2);
        wire += nested_frame;
        if (following_frame) {
            wire.append(
                "\x82\x08"
                "abcdefgh",
                10);
        }
        mask_source mask;
        websocket_protocol connection({.role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &mask, .max_buffered_input_bytes_ = wire.size()});
        EXPECT_TRUE(connection.feed(wire) == websocket_feed_status::accepted);
        const auto wrapper = connection.next_event();
        EXPECT_TRUE(wrapper && wrapper->message());
        if (!wrapper || !wrapper->message()) {
            return;
        }
        EXPECT_EQ(wrapper->message()->text(), nested_frame);

        // Feed bytes borrowed from the completed message while any following
        // frame is still buffered. The input bound requires reclaiming the
        // consumed wrapper before accepting the nested frame.
        EXPECT_TRUE(connection.feed(wrapper->message()->text()) == websocket_feed_status::accepted);
        if (following_frame) {
            const auto following = connection.next_event();
            EXPECT_TRUE(following && following->message());
            if (!following || !following->message()) {
                return;
            }
            EXPECT_EQ(following->message()->text(), "abcdefgh");
        }
        const auto nested = connection.next_event();
        EXPECT_TRUE(nested && nested->message());
        if (nested && nested->message()) {
            EXPECT_EQ(nested->message()->text(), "x");
        }
        EXPECT_TRUE(!connection.next_event());
        EXPECT_TRUE(connection.liveness_mode() == websocket_liveness_mode::open);
    }
}

TEST(Ruvia, ws_input_accepts_borrowed_message_payload_during_compaction) {
    for (const bool following_frame : {false, true}) {
        const std::string nested_frame("\x82\x01x", 3);
        std::string wire("\x82\x03", 2);
        wire += nested_frame;
        if (following_frame) {
            wire.append(
                "\x82\x08"
                "abcdefgh",
                10);
        }
        mask_source mask;
        http_io_buffer input;
        websocket_protocol connection(input, {.role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &mask});
        input.append(wire);
        const auto wrapper = connection.next_event();
        EXPECT_TRUE(wrapper && wrapper->message());
        if (!wrapper || !wrapper->message()) {
            return;
        }
        EXPECT_EQ(wrapper->message()->text(), nested_frame);

        // Append bytes borrowed from the completed message while any following
        // frame is still buffered. Making room must copy them before the
        // consumed wrapper is reclaimed.
        input.append(wrapper->message()->text());
        if (following_frame) {
            const auto following = connection.next_event();
            EXPECT_TRUE(following && following->message());
            if (!following || !following->message()) {
                return;
            }
            EXPECT_EQ(following->message()->text(), "abcdefgh");
        }
        const auto nested = connection.next_event();
        EXPECT_TRUE(nested && nested->message());
        if (nested && nested->message()) {
            EXPECT_EQ(nested->message()->text(), "x");
        }
        EXPECT_TRUE(!connection.next_event());
        EXPECT_TRUE(connection.liveness_mode() == websocket_liveness_mode::open);
    }
}

TEST(Ruvia, ws_public_masking_round_trips_over_odd_lengths_and_offsets) {
    mask_source mask;
    http_io_buffer sender_input;
    auto sender = client(sender_input, mask, protocol_byte_limit::unlimited());
    http_io_buffer receiver_input;
    websocket_protocol receiver(receiver_input, {.message_limit_ = protocol_byte_limit::unlimited()});
    for (const std::size_t length : {std::size_t{0}, std::size_t{1}, std::size_t{2}, std::size_t{3}, std::size_t{4}, std::size_t{5}, std::size_t{7}, std::size_t{8}, std::size_t{9}, std::size_t{15}, std::size_t{16}, std::size_t{17}, std::size_t{31}, std::size_t{33}, std::size_t{125}, std::size_t{126}, std::size_t{127}, std::size_t{1021}, std::size_t{65535}, std::size_t{65537}}) {
        std::string payload_value(length, '\0');
        for (std::size_t i = 0; i < length; ++i) {
            payload_value[i] = static_cast<char>((i * 31U + length) & 0xFFU);
        }
        // A leading frame of `offset` bytes moves where the payload lands in
        // the receiver's input, so every alignment is unmasked in place.
        for (std::size_t offset = 0; offset < 8; ++offset) {
            const std::string leading(offset, 'L');
            EXPECT_TRUE(sender.submit_frame(websocket_opcode::binary, leading) == websocket_frame_submit_status::accepted);
            const auto leading_wire = drain(sender);
            EXPECT_TRUE(sender.submit_frame(websocket_opcode::binary, payload_value) == websocket_frame_submit_status::accepted);
            const auto wire = drain(sender);

            // Check the wire against RFC 6455 section 5.3 directly: a mask that
            // is only self-inverse would still round-trip.
            const std::size_t header_size = 2 + (length <= 125 ? 0 : (length <= 0xFFFF ? 2 : 8));
            EXPECT_EQ(wire.size(), header_size + 4 + length);
            if (wire.size() != header_size + 4 + length) {
                return;
            }
            const auto key = std::string_view(wire).substr(header_size, 4);
            bool masked_on_wire = true;
            for (std::size_t i = 0; i < length; ++i) {
                masked_on_wire = masked_on_wire && wire[header_size + 4 + i] == static_cast<char>(payload_value[i] ^ key[i % 4]);
            }
            EXPECT_TRUE(masked_on_wire);

            const auto frames = leading_wire + wire;
            receiver_input.append(frames);
            const auto leading_event = receiver.next_event();
            EXPECT_TRUE(leading_event && leading_event->message());
            if (leading_event && leading_event->message()) {
                EXPECT_EQ(leading_event->message()->text(), leading);
            }
            const auto event = receiver.next_event();
            EXPECT_TRUE(event && event->message());
            if (event && event->message()) {
                EXPECT_TRUE(event->message()->text() == payload_value);
            }
        }
    }
}

TEST(Ruvia, ws_submission_copies_a_slice_of_partially_sent_output) {
    const auto payload = window_probe_prefix(512);
    // A short acknowledgement forces growth; a long one permits compaction.
    for (const auto acknowledged : {16U, 384U}) {
        websocket_protocol sender;
        ASSERT_EQ(sender.submit_frame(websocket_opcode::binary, payload), websocket_frame_submit_status::accepted);
        ASSERT_EQ(sender.consume_output(acknowledged), websocket_output_consume_status::pending);
        const auto queued = sender.output_plan().frame_text();
        const auto slice = queued.substr(9, 64);
        std::string expected(queued);
        expected.append("\x82\x40").append(slice);

        ASSERT_EQ(sender.submit_frame(websocket_opcode::binary, websocket_borrowed_payload(slice)), websocket_frame_submit_status::accepted);
        const auto plan = sender.output_plan();
        EXPECT_TRUE(plan.borrowed_payload_text().empty());
        EXPECT_EQ(plan.frame_text(), expected);
    }
}

TEST(Ruvia, ws_server_borrowed_frame_follows_pending_output_until_drained) {
    http_io_buffer input;
    websocket_protocol protocol(input, {.message_limit_ = protocol_byte_limit::unlimited()});
    const std::string payload_value(300, 'b');
    EXPECT_TRUE(protocol.submit_frame(websocket_opcode::binary, websocket_borrowed_payload(payload_value)) == websocket_frame_submit_status::accepted);
    auto plan = protocol.output_plan();
    EXPECT_EQ(plan.frame_text().size(), std::size_t{4});
    EXPECT_TRUE(plan.borrowed_payload_text().data() == payload_value.data());
    EXPECT_EQ(plan.size(), std::size_t{304});

    // A partial write may end inside the borrowed payload.
    EXPECT_TRUE(protocol.consume_output(104) == websocket_output_consume_status::pending);
    plan = protocol.output_plan();
    EXPECT_TRUE(plan.frame_text().empty());
    EXPECT_TRUE(plan.borrowed_payload_text().data() == payload_value.data() + 100);
    EXPECT_EQ(plan.borrowed_payload_text().size(), std::size_t{200});
    EXPECT_TRUE(protocol.consume_output(201) == websocket_output_consume_status::out_of_range);
    EXPECT_TRUE(protocol.consume_output(200) == websocket_output_consume_status::drained);
    EXPECT_EQ(protocol.output_plan().size(), std::size_t{0});

    // Output queued behind a borrowed payload copies it first, so the wire
    // keeps submission order and no longer depends on the caller's bytes.
    std::string message_value("hello");
    EXPECT_TRUE(protocol.submit_frame(websocket_opcode::text, websocket_borrowed_payload(message_value)) == websocket_frame_submit_status::accepted);
    mask_source mask;
    http_io_buffer peer_input;
    auto peer = client(peer_input, mask);
    EXPECT_TRUE(peer.submit_frame(websocket_opcode::ping, "p") == websocket_frame_submit_status::accepted);
    input.append(drain(peer));
    const auto ping = protocol.next_event();
    EXPECT_TRUE(ping && ping->ping());
    message_value[0] = 'X';
    plan = protocol.output_plan();
    EXPECT_TRUE(plan.borrowed_payload_text().empty());
    const std::string wire(plan.frame_text());
    EXPECT_TRUE(protocol.consume_output(wire.size()) == websocket_output_consume_status::drained);
    peer_input.append(wire);
    const auto message = peer.next_event();
    EXPECT_TRUE(message && message->message());
    if (message && message->message()) {
        EXPECT_EQ(message->message()->text(), "hello");
    }
    const auto pong = peer.next_event();
    EXPECT_TRUE(pong && pong->pong());
    if (pong && pong->pong()) {
        EXPECT_EQ(pong->pong()->text(), "p");
    }
}

TEST(Ruvia, ws_server_borrowed_frame_owns_compressed_output) {
    http_io_buffer input;
    websocket_protocol protocol(input, {.message_limit_ = protocol_byte_limit::unlimited(), .compression_ = websocket_compression{.enabled_ = true}});
    const std::string payload_value(4096, 'x');
    EXPECT_TRUE(protocol.submit_frame(websocket_opcode::binary, websocket_borrowed_payload(payload_value)) == websocket_frame_submit_status::accepted);
    const auto plan = protocol.output_plan();
    EXPECT_TRUE(plan.borrowed_payload_text().empty());
    EXPECT_TRUE(!plan.frame_text().empty() && (static_cast<unsigned char>(plan.frame_text()[0]) & 0x40U) != 0);
    EXPECT_TRUE(protocol.submit_frame(websocket_opcode::binary, websocket_borrowed_payload(payload_value), {.compress_ = false}) == websocket_frame_submit_status::accepted);
    EXPECT_TRUE(protocol.output_plan().borrowed_payload_text().data() == payload_value.data());
}

TEST(Ruvia, ws_public_receive_windows_accept_legal_zlib_back_references) {
    for (const int window : {8, 15}) {
        SCOPED_TRACE(window);
        // zlib's 9-bit deflater emits no distances larger than 250, making
        // it interoperable with an 8-bit receiver. For 15 bits, use a
        // distance beyond what 14 bits can represent. Both repeats cross
        // the receiver's output-buffer boundary.
        const auto prefix = window_probe_prefix(window == 8 ? 8192 : 24576);
        const std::size_t distance = window == 8 ? 240 : 20000;
        auto message = prefix;
        message.append(prefix, prefix.size() - distance, 240);
        z_stream stream{};
        ASSERT_EQ(deflateInit2(&stream, 6, Z_DEFLATED, -(std::max)(window, 9), 8, Z_DEFAULT_STRATEGY), Z_OK);
        std::string compressed(message.size() + 256, '\0');
        stream.next_in = reinterpret_cast<Bytef*>(message.data());
        stream.avail_in = static_cast<uInt>(message.size());
        stream.next_out = reinterpret_cast<Bytef*>(compressed.data());
        stream.avail_out = static_cast<uInt>(compressed.size());
        const auto status = deflate(&stream, Z_SYNC_FLUSH);
        const auto compressed_size = compressed.size() - stream.avail_out;
        deflateEnd(&stream);
        ASSERT_EQ(status, Z_OK);
        ASSERT_GE(compressed_size, 4U);
        // Ensure the peer actually used the repeated block, rather than
        // emitting all literals and making the window bound immaterial.
        ASSERT_LT(compressed_size, prefix.size() + 120);
        compressed.resize(compressed_size - 4);

        for (const bool no_takeover : {false, true}) {
            SCOPED_TRACE(no_takeover);
            client_endpoint client({.enabled_ = true, .server_no_context_takeover_ = no_takeover, .server_max_window_bits_ = window});
            websocket_frame_header_bytes header;
            const auto header_size = encode_websocket_frame_header(header, static_cast<std::uint8_t>(websocket_opcode::binary), compressed.size(), {.final_ = true, .rsv1_ = true});
            client.input_.append(as_chars(std::span(header).first(header_size)));
            client.input_.append(compressed);
            const auto event = client.protocol_.next_event();
            ASSERT_TRUE(event && event->message());
            EXPECT_EQ(event->message()->text(), message);
        }
    }
}

TEST(Ruvia, ws_public_receiver_accepts_non_minimal_payload_length_forms) {
    // RFC 6455 section 5.2 makes the minimal length form a sender obligation;
    // the longer forms still delimit the frame exactly, so a receiver reads
    // them instead of failing the connection.
    const std::string sixteen_bit("\x81\xfe\x00\x05\x00\x00\x00\x00hello", 13);
    const std::string sixty_four_bit("\x81\xff\x00\x00\x00\x00\x00\x00\x00\x05\x00\x00\x00\x00hello", 19);
    const std::string control_sixteen_bit("\x89\xfe\x00\x02\x00\x00\x00\x00hi", 10);
    for (const auto& wire : {sixteen_bit, sixty_four_bit}) {
        http_io_buffer input;
        websocket_protocol server(input);
        input.append(wire);
        const auto event = server.next_event();
        EXPECT_TRUE(event && event->message() && event->message()->text() == "hello");
    }
    http_io_buffer input;
    websocket_protocol server(input);
    input.append(control_sixteen_bit);
    const auto event = server.next_event();
    EXPECT_TRUE(event && event->ping() && event->ping()->text() == "hi");
}

TEST(Ruvia, ws_public_feed_reports_backpressure_when_initial_buffer_exceeds_limit) {
    http_io_buffer input;
    input.append("123456789");
    websocket_protocol connection(input, {.max_buffered_input_bytes_ = 8});
    EXPECT_TRUE(connection.feed("x") == websocket_feed_status::backpressured);
    EXPECT_EQ(input.size(), std::size_t{9});
}

TEST(Ruvia, ws_receive_ceiling_is_early_directional_and_only_tightens) {
    for (const std::size_t receive_limit : {std::size_t{256}, std::size_t{2048}}) {
        const auto effective = (std::min)(receive_limit, std::size_t{1024});
        websocket_protocol receiver({.message_limit_ = protocol_byte_limit::limited(1024), .receive_message_limit_ = protocol_byte_limit::limited(receive_limit)});
        EXPECT_EQ(receiver.submit_frame(websocket_opcode::binary, std::string(1024, 'r'), {.compress_ = false}), websocket_frame_submit_status::accepted);
        (void)drain(receiver);
        EXPECT_EQ(receiver.submit_frame(websocket_opcode::binary, std::string(1025, 'r'), {.compress_ = false}), websocket_frame_submit_status::message_too_large);
        // 仅发送帧头，无正文：在分配或等待完整消息前拒绝声明的超限长度。
        std::string header("\x82\xfe", 2);
        header.push_back(static_cast<char>((effective + 1) >> 8));
        header.push_back(static_cast<char>((effective + 1) & 0xff));
        header.append(4, '\0');
        EXPECT_EQ(receiver.feed(header), websocket_feed_status::accepted);
        const auto failure = receiver.next_event();
        ASSERT_TRUE(failure && failure->protocol_error());
        EXPECT_EQ(failure->protocol_error()->close_code(), websocket_close_code(1009));
    }
    // 各分片单独合法，累计消息长度仍受同一个接收上限约束。
    const std::string first("\x02\x83\0\0\0\0abc", 9);
    const std::string last("\x80\x82\0\0\0\0de", 8);
    for (const bool split : {false, true}) {
        websocket_protocol receiver({.receive_message_limit_ = protocol_byte_limit::limited(4)});
        ASSERT_EQ(receiver.feed(first), websocket_feed_status::accepted);
        if (split) {
            EXPECT_FALSE(receiver.next_event());
        }
        ASSERT_EQ(receiver.feed(last), websocket_feed_status::accepted);
        const auto failure = receiver.next_event();
        ASSERT_TRUE(failure && failure->protocol_error());
        EXPECT_EQ(failure->protocol_error()->close_code(), websocket_close_code(1009));
    }
}

TEST(Ruvia, ws_rejects_stray_continuations_and_interleaved_data_after_an_empty_first_frame) {
    constexpr std::string_view unexpected_continuation("\x80\x80\0\0\0\0", 6);
    constexpr std::string_view interrupted_message("\x01\x80\0\0\0\0\x82\x80\0\0\0\0", 12);
    for (const auto wire : {unexpected_continuation, interrupted_message}) {
        websocket_protocol receiver;
        ASSERT_EQ(receiver.feed(wire), websocket_feed_status::accepted);
        const auto failure = receiver.next_event();
        ASSERT_TRUE(failure && failure->protocol_error());
        EXPECT_EQ(failure->protocol_error()->close_code(), websocket_close_code(1002));
    }
}

TEST(Ruvia, ws_fragmented_deflate_enforces_uncompressed_message_limit) {
    {
        websocket_protocol sender({.message_limit_ = protocol_byte_limit::limited(1000), .compression_ = websocket_compression{.enabled_ = true}});
        const std::string first_chunk(600, 'a');
        const std::string second_chunk(500, 'a');
        EXPECT_EQ(sender.submit_frame(websocket_opcode::binary, first_chunk, {.final_ = false, .compress_ = true}), websocket_frame_submit_status::accepted);
        EXPECT_EQ(sender.submit_frame(websocket_opcode::binary, second_chunk, {.final_ = true, .compress_ = true}), websocket_frame_submit_status::message_too_large);
    }
    {
        websocket_protocol sender({.message_limit_ = protocol_byte_limit::limited(64), .compression_ = websocket_compression{.enabled_ = true}});
        std::string incompressible(64, '\0');
        std::uint64_t rng = 0x517cc1b727220a95ULL;
        for (char& ch : incompressible) {
            rng ^= rng << 13U;
            rng ^= rng >> 7U;
            rng ^= rng << 17U;
            ch = static_cast<char>(rng & 0xffU);
        }
        const std::string_view view(incompressible);
        EXPECT_EQ(sender.submit_frame(websocket_opcode::binary, view.substr(0, 32), {.final_ = false, .compress_ = true}), websocket_frame_submit_status::accepted);
        EXPECT_EQ(sender.submit_frame(websocket_opcode::binary, view.substr(32, 32), {.final_ = true, .compress_ = true}), websocket_frame_submit_status::accepted);
    }
}

namespace {
// Grants receive storage up to limit_ bytes and records the charge.
struct receive_budget final {
    std::size_t limit_;
    std::size_t held_{0};
    static bool resize(void* context, std::size_t bytes) noexcept {
        auto& self = *static_cast<receive_budget*>(context);
        if (bytes > self.limit_) {
            return false;
        }
        self.held_ = bytes;
        return true;
    }
};
}  // namespace

TEST(Ruvia, ws_buffered_fragments_fit_the_input_budget_and_can_feed_the_next_message) {
    mask_source masks;
    websocket_protocol sender({.role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &masks});
    const auto content = window_probe_prefix(2048);
    ASSERT_EQ(sender.submit_frame(websocket_opcode::binary, content), websocket_frame_submit_status::accepted);
    const auto nested = drain(sender);
    const std::string_view bytes(nested);
    ASSERT_EQ(sender.submit_frame(websocket_opcode::binary, bytes.substr(0, 64), {.final_ = false}), websocket_frame_submit_status::accepted);
    ASSERT_EQ(sender.submit_frame(websocket_opcode::binary, bytes.substr(64, 512), {.final_ = false}), websocket_frame_submit_status::accepted);
    ASSERT_EQ(sender.submit_frame(websocket_opcode::binary, bytes.substr(576)), websocket_frame_submit_status::accepted);
    ASSERT_EQ(sender.submit_frame(websocket_opcode::text, "tail"), websocket_frame_submit_status::accepted);
    const auto wire = drain(sender);

    // The entire message is already in the input allocation. No extra receive
    // capacity is available, even transiently, for a second copy.
    receive_budget budget{.limit_ = 0};
    websocket_protocol receiver({.max_buffered_input_bytes_ = wire.size(), .receive_storage_ = {.resize_ = &receive_budget::resize, .context_ = &budget}});
    ASSERT_EQ(receiver.feed(wire), websocket_feed_status::accepted);
    const auto wrapper = receiver.next_event();
    ASSERT_TRUE(wrapper && wrapper->message());
    ASSERT_EQ(wrapper->message()->text(), nested);
    ASSERT_EQ(receiver.feed(wrapper->message()->text()), websocket_feed_status::accepted);
    const auto tail = receiver.next_event();
    ASSERT_TRUE(tail && tail->message());
    EXPECT_EQ(tail->message()->text(), "tail");
    const auto inner = receiver.next_event();
    ASSERT_TRUE(inner && inner->message());
    EXPECT_EQ(inner->message()->text(), content);
    EXPECT_EQ(receiver.bytes_received(), wire.size() + nested.size());
}

TEST(Ruvia, ws_fragment_prefix_survives_a_partial_continuation_or_control_event) {
    const std::string prefix(18000, 'a');
    const std::string suffix(300, 'b');
    for (const bool ping : {false, true}) {
        websocket_protocol sender;
        ASSERT_EQ(sender.submit_frame(websocket_opcode::binary, prefix, {.final_ = false}), websocket_frame_submit_status::accepted);
        if (ping) {
            ASSERT_EQ(sender.submit_frame(websocket_opcode::ping, "tick"), websocket_frame_submit_status::accepted);
        }
        ASSERT_EQ(sender.submit_frame(websocket_opcode::binary, suffix), websocket_frame_submit_status::accepted);
        const auto wire = drain(sender);
        const std::string_view bytes(wire);
        const auto split = wire.size() - 100;
        http_io_buffer input;
        receive_budget budget{.limit_ = 128 * 1024};
        websocket_protocol receiver(input, {.role_ = websocket_protocol_role::client, .mask_key_generator_ = &zero_mask, .receive_storage_ = {.resize_ = &receive_budget::resize, .context_ = &budget}});
        input.append(bytes.substr(0, split));
        const auto event = receiver.next_event();
        if (ping) {
            ASSERT_TRUE(event && event->ping());
            EXPECT_EQ(event->ping()->text(), "tick");
        } else {
            EXPECT_FALSE(event);
            EXPECT_EQ(receiver.needed_input_bytes(), 100U);
        }
        EXPECT_TRUE(receiver.message_pending());
        EXPECT_GE(budget.held_, prefix.size());

        input.reserve(input.capacity() + 1);
        input.append(bytes.substr(split));
        const auto message = receiver.next_event();
        ASSERT_TRUE(message && message->message());
        EXPECT_EQ(message->message()->text(), prefix + suffix);
        EXPECT_FALSE(receiver.message_pending());
        EXPECT_FALSE(receiver.next_event());
        EXPECT_EQ(budget.held_, 0U);
    }
}

TEST(Ruvia, ws_peer_close_discards_unfinished_message_in_both_roles) {
    for (const auto receive_role : {websocket_protocol_role::server, websocket_protocol_role::client}) {
        const bool receive_as_client = receive_role == websocket_protocol_role::client;
        receive_budget budget{.limit_ = 128 * 1024};
        websocket_protocol receiver({.role_ = receive_role, .mask_key_generator_ = &zero_mask, .receive_storage_ = {.resize_ = &receive_budget::resize, .context_ = &budget}});
        websocket_protocol sender({.role_ = receive_as_client ? websocket_protocol_role::server : websocket_protocol_role::client, .mask_key_generator_ = &zero_mask});
        const std::string fragment(32 * 1024, 'f');
        ASSERT_EQ(sender.submit_frame(websocket_opcode::text, fragment, {.final_ = false}), websocket_frame_submit_status::accepted);
        ASSERT_EQ(receiver.feed(drain(sender)), websocket_feed_status::accepted);
        EXPECT_FALSE(receiver.next_event());
        EXPECT_TRUE(receiver.message_pending());
        EXPECT_GE(budget.held_, fragment.size());

        ASSERT_EQ(sender.submit_close(websocket_close_status::normal_closure, "done"), websocket_close_submit_status::accepted);
        ASSERT_EQ(receiver.feed(drain(sender)), websocket_feed_status::accepted);
        const auto closed = receiver.next_event();
        ASSERT_TRUE(closed && closed->close());
        EXPECT_EQ(closed->close()->close_code(), websocket_close_status::normal_closure);
        EXPECT_EQ(closed->close()->reason(), "done");
        EXPECT_FALSE(receiver.message_pending());
        EXPECT_EQ(budget.held_, 0U);

        ASSERT_EQ(sender.feed(drain(receiver)), websocket_feed_status::accepted);
        const auto echoed = sender.next_event();
        ASSERT_TRUE(echoed && echoed->close());
        EXPECT_EQ(receiver.liveness_mode(), receive_as_client ? websocket_liveness_mode::awaiting_peer_eof : websocket_liveness_mode::inactive);
        if (receive_as_client) {
            EXPECT_FALSE(receiver.next_event());
            EXPECT_FALSE(receiver.message_pending());
            receiver.notify_transport_eof();
        }
        EXPECT_EQ(receiver.output_plan().disposition(), websocket_transport_disposition::end_transport);
    }
}

TEST(Ruvia, ws_receive_storage_budget_bounds_reassembly_and_reports_pending_input) {
    mask_source mask;
    http_io_buffer sender_input;
    auto sender = client(sender_input, mask);
    receive_budget budget{.limit_ = 100000};
    http_io_buffer input;
    websocket_protocol receiver(input, {.receive_storage_ = {.resize_ = &receive_budget::resize, .context_ = &budget}});
    const std::string fragment(30000, 'f');
    EXPECT_FALSE(receiver.message_pending());

    // A partly received frame, then an open fragmented message, are pending.
    EXPECT_EQ(sender.submit_frame(websocket_opcode::binary, fragment, {.final_ = false}), websocket_frame_submit_status::accepted);
    const auto first = drain(sender);
    input.append(std::string_view(first).substr(0, 10));
    EXPECT_FALSE(receiver.next_event());
    EXPECT_TRUE(receiver.message_pending());
    input.append(std::string_view(first).substr(10));
    EXPECT_FALSE(receiver.next_event());
    EXPECT_TRUE(receiver.message_pending());
    EXPECT_GE(budget.held_, fragment.size());

    // Within the budget the message completes; the next poll releases its storage.
    EXPECT_EQ(sender.submit_frame(websocket_opcode::binary, fragment), websocket_frame_submit_status::accepted);
    input.append(drain(sender));
    const auto message = receiver.next_event();
    ASSERT_TRUE(message && message->message());
    EXPECT_EQ(message->message()->text(), fragment + fragment);
    EXPECT_FALSE(receiver.message_pending());
    EXPECT_FALSE(receiver.next_event());
    EXPECT_EQ(budget.held_, std::size_t{0});

    // Growing past the budget fails the message as too large (Close 1009),
    // far below the receive message limit.
    for (int index = 0; index != 2; ++index) {
        EXPECT_EQ(sender.submit_frame(websocket_opcode::binary, fragment, {.final_ = false}), websocket_frame_submit_status::accepted);
        input.append(drain(sender));
        EXPECT_FALSE(receiver.next_event());
    }
    EXPECT_EQ(sender.submit_frame(websocket_opcode::binary, fragment, {.final_ = false}), websocket_frame_submit_status::accepted);
    input.append(drain(sender));
    const auto failure = receiver.next_event();
    ASSERT_TRUE(failure && failure->protocol_error());
    EXPECT_EQ(failure->protocol_error()->close_code(), websocket_close_code(1009));
    EXPECT_EQ(receiver.termination(), websocket_termination::message_too_large);
    EXPECT_LE(budget.held_, budget.limit_);
}

TEST(Ruvia, ws_receive_storage_budget_bounds_inflated_messages) {
    websocket_deflate_codecs codecs;
    // The private inflater of a takeover direction, then the shared one.
    for (const bool shared : {false, true}) {
        const websocket_compression compression{.enabled_ = true, .client_no_context_takeover_ = shared};
        mask_source mask;
        http_io_buffer sender_input;
        websocket_protocol sender(sender_input, {.message_limit_ = protocol_byte_limit::unlimited(), .compression_ = compression, .role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &mask});
        receive_budget budget{.limit_ = 64 * 1024};
        http_io_buffer input;
        websocket_protocol receiver(input, {.compression_ = compression, .shared_deflate_ = shared ? &codecs : nullptr, .receive_storage_ = {.resize_ = &receive_budget::resize, .context_ = &budget}});

        const std::string small(20000, 'z');
        EXPECT_EQ(sender.submit_frame(websocket_opcode::text, small), websocket_frame_submit_status::accepted);
        input.append(drain(sender));
        const auto message = receiver.next_event();
        ASSERT_TRUE(message && message->message());
        EXPECT_EQ(message->message()->text(), small);
        EXPECT_GE(budget.held_, small.size());

        // A few hundred compressed bytes that inflate past the budget.
        const std::string large(200000, 'z');
        EXPECT_EQ(sender.submit_frame(websocket_opcode::text, large), websocket_frame_submit_status::accepted);
        input.append(drain(sender));
        const auto failure = receiver.next_event();
        ASSERT_TRUE(failure && failure->protocol_error());
        EXPECT_EQ(failure->protocol_error()->close_code(), websocket_close_code(1009));
        EXPECT_EQ(receiver.termination(), websocket_termination::message_too_large);
        EXPECT_LE(budget.held_, budget.limit_);

        if (shared) {
            // The budget failure must not leave the shared inflater mid-message.
            constexpr std::string_view next = "next compressed message";
            std::string compressed;
            ASSERT_TRUE(codecs.deflate_message(next, compressed, {.compression_level_ = 6, .window_bits_ = 15}));
            std::string decoded;
            EXPECT_EQ(codecs.inflate_message(compressed, decoded, protocol_byte_limit::limited(next.size())), websocket_inflate_status::ok);
            EXPECT_EQ(decoded, next);
        }
    }
}

TEST(Ruvia, ws_rfc7692_stored_message_appends_and_preserves_aliased_input) {
    websocket_deflate_codecs codecs;
    const std::string payload(20 * 1024, 'z');
    std::string wire = payload;
    ASSERT_TRUE(codecs.deflate_message(std::string_view(wire), wire, {.compression_level_ = 0, .window_bits_ = 15}));
    EXPECT_EQ(std::string_view(wire).substr(0, payload.size()), payload);

    std::string decoded;
    const auto compressed = std::string_view(wire).substr(payload.size());
    ASSERT_EQ(codecs.inflate_message(compressed, decoded, protocol_byte_limit::limited(payload.size())), websocket_inflate_status::ok);
    EXPECT_EQ(decoded, payload);
}

TEST(Ruvia, websocket_deflate_accepts_bfinal_blocks_and_settles_receive_storage_budget_on_failure) {
    // 1. RFC 7692 §7.2.1 permits compressed frames ending in a BFINAL=1 block
    // with the trailing 0x00 0x00 0xFF 0xFF stripped.
    {
        http_io_buffer server_in;
        websocket_protocol server(server_in, {.compression_ = {.enabled_ = true}});
        // Masked client RSV1+FIN text frames: "\x01" -> "" and "\xF2\x48\xCD\xC9\xC9\x07\x04" -> "Hello" (zero mask key).
        const std::string empty_bfinal_frame("\xC1\x81\x00\x00\x00\x00\x01", 7);
        const std::string hello_bfinal_frame("\xC1\x87\x00\x00\x00\x00\xF2\x48\xCD\xC9\xC9\x07\x04", 13);
        ASSERT_EQ(server.feed(empty_bfinal_frame), websocket_feed_status::accepted);
        const auto ev1 = server.next_event();
        ASSERT_TRUE(ev1.has_value() && ev1->message() != nullptr);
        EXPECT_EQ(ev1->message()->text(), "");

        ASSERT_EQ(server.feed(hello_bfinal_frame), websocket_feed_status::accepted);
        const auto ev2 = server.next_event();
        ASSERT_TRUE(ev2.has_value() && ev2->message() != nullptr);
        EXPECT_EQ(ev2->message()->text(), "Hello");
    }

    // 2. Protocol failure after fragmented reassembly/inflate growth settles the
    // shared websocket_receive_storage_budget back to 0 inside next_event().
    {
        std::size_t live_budget_bytes = 0;
        const ruvia::websocket_receive_storage_budget budget{
            .resize_ = [](void* ctx, std::size_t bytes) noexcept {
            *static_cast<std::size_t*>(ctx) = bytes;
            return true;
        },
            .context_ = &live_budget_bytes,
        };
        http_io_buffer server_in;
        websocket_protocol server(server_in, {
                                                 .message_limit_ = protocol_byte_limit::limited(128),
                                                 .receive_storage_ = budget,
                                             });
        auto append_masked_fragment = [](std::string& wire, std::uint8_t first_byte, std::string_view payload) {
            wire.push_back(static_cast<char>(first_byte));
            wire.push_back(static_cast<char>(0x80U | static_cast<std::uint8_t>(payload.size())));
            wire.append(4, '\0');
            wire.append(payload);
        };
        std::string frag1;
        append_masked_fragment(frag1, 0x01U, std::string(60, 'a'));
        std::string frag2;
        append_masked_fragment(frag2, 0x00U, std::string(40, 'b'));
        ASSERT_EQ(server.feed(frag1 + frag2), websocket_feed_status::accepted);
        EXPECT_FALSE(server.next_event().has_value());
        EXPECT_GT(live_budget_bytes, std::size_t{0});

        // Third fragment exceeds message_limit_ (100 + 50 > 128) -> Close 1009, budget settled to 0.
        std::string frag3;
        append_masked_fragment(frag3, 0x80U, std::string(50, 'c'));
        ASSERT_EQ(server.feed(frag3), websocket_feed_status::accepted);
        const auto err_ev = server.next_event();
        ASSERT_TRUE(err_ev.has_value() && err_ev->protocol_error() != nullptr);
        EXPECT_EQ(err_ev->protocol_error()->close_code().value(), std::uint16_t{1009});
        EXPECT_EQ(live_budget_bytes, std::size_t{0});
    }
}
