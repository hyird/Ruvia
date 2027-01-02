#include "ruvia/websocket_protocol.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <zlib.h>

#include "ruvia/byte_view.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/websocket_frame.h"
#include "websocket_fixture.h"

namespace {

using namespace ruvia;
using namespace ruvia::test::ws;
using namespace std::string_view_literals;

template <typename payload_type>
concept can_submit_borrowed = requires(websocket_protocol& p, payload_type&& payload) {
    p.submit_borrowed_frame(websocket_opcode::text, std::forward<payload_type>(payload));
};
static_assert(!can_submit_borrowed<std::string> && !can_submit_borrowed<std::vector<std::byte>> && can_submit_borrowed<const std::string&> && can_submit_borrowed<std::string_view> && can_submit_borrowed<const std::vector<std::byte>&>);

struct peer_pair final {
    mask_source masks_;
    websocket_protocol cli_, srv_;
    explicit peer_pair(websocket_compression comp = {}) :
        cli_({.compression_ = comp, .role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &masks_}),
        srv_({.compression_ = comp}) {}
    websocket_protocol& init(bool cli_first) {
        return cli_first ? cli_ : srv_;
    }
    websocket_protocol& resp(bool cli_first) {
        return cli_first ? srv_ : cli_;
    }
};

void send_ok(websocket_protocol& p, websocket_opcode op, std::string_view data, websocket_frame_options opts = {}) {
    ASSERT_EQ(p.submit_frame(op, data, opts), websocket_frame_submit_status::accepted);
}
std::string send_drain(websocket_protocol& p, websocket_opcode op, std::string_view data, websocket_frame_options opts = {}) {
    EXPECT_EQ(p.submit_frame(op, data, opts), websocket_frame_submit_status::accepted);
    return drain(p);
}
void close_ok(websocket_protocol& p, websocket_close_code code, std::string_view reason = {}) {
    ASSERT_EQ(p.submit_close(code, reason), websocket_close_submit_status::accepted);
}
std::string close_drain(websocket_protocol& p, websocket_close_code code, std::string_view reason = {}) {
    EXPECT_EQ(p.submit_close(code, reason), websocket_close_submit_status::accepted);
    return drain(p);
}
void feed_ok(websocket_protocol& p, std::string_view data) {
    ASSERT_EQ(p.feed(data), websocket_feed_status::accepted);
}
void relay(websocket_protocol& from, websocket_protocol& to) {
    feed_ok(to, drain(from));
}
void send_relay(websocket_protocol& from, websocket_protocol& to, websocket_opcode op, std::string_view data, websocket_frame_options opts = {}) {
    send_ok(from, op, data, opts);
    relay(from, to);
}
void expect_ping(websocket_protocol& p, std::string_view expected) {
    const auto ev = p.next_event();
    ASSERT_TRUE(ev && ev->ping() && ev->ping()->text() == expected);
}
void expect_pong(websocket_protocol& p, std::string_view expected) {
    const auto ev = p.next_event();
    ASSERT_TRUE(ev && ev->pong() && ev->pong()->text() == expected);
}
void expect_transport_end(websocket_protocol& p, std::optional<websocket_termination> term = std::nullopt) {
    const auto ev = p.next_event();
    ASSERT_TRUE(ev && ev->transport_end() && (!term || p.termination() == *term));
}
void finish_client_eof(websocket_protocol& cli, std::optional<websocket_termination> term = std::nullopt) {
    cli.notify_transport_eof();
    expect_transport_end(cli, term);
    ASSERT_EQ(cli.output_plan().disposition(), websocket_transport_disposition::end_transport);
    cli.commit_transport_end();
    EXPECT_EQ(cli.liveness_mode(), websocket_liveness_mode::inactive);
}

struct receive_budget final {
    std::size_t limit_, held_{0};
    static bool resize(void* ctx, std::size_t bytes) noexcept {
        auto& self = *static_cast<receive_budget*>(ctx);
        if (bytes > self.limit_) {
            return false;
        }
        self.held_ = bytes;
        return true;
    }
    [[nodiscard]] websocket_receive_storage_budget view() noexcept {
        return {.resize_ = &receive_budget::resize, .context_ = this};
    }
};

std::string masked_frame(std::uint8_t first_byte, std::string_view payload) {
    return std::string{static_cast<char>(first_byte), static_cast<char>(0x80U | static_cast<std::uint8_t>(payload.size()))}.append(4, '\0').append(payload);
}

}  // namespace

TEST(Ruvia, ws_deflate_per_frame_utf8_borrowed_and_wire_bytes) {
    const websocket_compression comp{.enabled_ = true};
    websocket_protocol server({.receive_message_limit_ = protocol_byte_limit::unlimited(), .send_message_limit_ = protocol_byte_limit::unlimited(), .compression_ = comp, .deflater_ = {.compression_level_ = 6}});
    const std::string text_200(200, 'x'), payload_4k(4096, 'x'), non_utf8(128, '\xff');

    auto out = send_drain(server, websocket_opcode::text, text_200, {.compress_ = false});
    ASSERT_TRUE(!out.empty() && (static_cast<unsigned char>(out[0]) & 0x40U) == 0U);
    out = send_drain(server, websocket_opcode::text, text_200);
    ASSERT_TRUE(!out.empty() && (static_cast<unsigned char>(out[0]) & 0x40U) != 0U);

    ASSERT_EQ(server.submit_borrowed_frame(websocket_opcode::binary, payload_4k), websocket_frame_submit_status::accepted);
    const auto plan = server.output_plan();
    EXPECT_TRUE(plan.borrowed_payload_text().empty() && !plan.frame_text().empty() && (static_cast<unsigned char>(plan.frame_text()[0]) & 0x40U) != 0);
    ASSERT_EQ(server.submit_borrowed_frame(websocket_opcode::binary, payload_4k, {.compress_ = false}), websocket_frame_submit_status::accepted);
    EXPECT_EQ(server.output_plan().borrowed_payload_text().data(), payload_4k.data());
    (void)drain(server);

    peer_pair p(comp);
    const auto wire_4k = send_drain(p.srv_, websocket_opcode::text, payload_4k);
    EXPECT_TRUE(wire_4k.size() < payload_4k.size() && p.srv_.bytes_sent() == wire_4k.size());
    feed_ok(p.cli_, wire_4k);
    expect_message(p.cli_, payload_4k);
    EXPECT_EQ(p.cli_.bytes_received(), wire_4k.size());

    auto bin_wire = send_drain(server, websocket_opcode::binary, non_utf8);
    ASSERT_TRUE(!bin_wire.empty() && static_cast<unsigned char>(bin_wire[0]) == 0xC2U);
    websocket_protocol bin_rx({.compression_ = comp, .role_ = websocket_protocol_role::client, .mask_key_generator_ = &zero_mask}), txt_rx({.compression_ = comp, .role_ = websocket_protocol_role::client, .mask_key_generator_ = &zero_mask});
    feed_ok(bin_rx, bin_wire);
    expect_message(bin_rx, non_utf8, websocket_opcode::binary);
    bin_wire[0] = static_cast<char>(0xC1U);
    feed_ok(txt_rx, bin_wire);
    expect_error(txt_rx, 1007, websocket_termination::invalid_payload_data);
}

TEST(Ruvia, ws_eof_close_and_transport_end_semantics) {
    websocket_protocol p1, p2, p3;
    close_ok(p1, websocket_close_status::normal_closure, "done");
    EXPECT_TRUE(p1.output_plan().disposition() == websocket_transport_disposition::keep_open && !drain(p1).empty() && p1.output_plan().disposition() == websocket_transport_disposition::keep_open);
    p1.notify_transport_eof();
    EXPECT_EQ(p1.output_plan().disposition(), websocket_transport_disposition::end_transport);

    send_ok(p2, websocket_opcode::text, "unsent");
    ASSERT_TRUE(p2.output_plan().frame_text().size() > 1U && p2.consume_output(1) == websocket_output_consume_status::pending);
    p2.notify_transport_eof();
    EXPECT_TRUE(p2.output_plan().frame_text().empty() && p2.output_plan().disposition() == websocket_transport_disposition::end_transport && p2.consume_output(0) == websocket_output_consume_status::drained);
    p2.commit_transport_end();
    EXPECT_EQ(p2.abort(), websocket_abort_disposition::no_transport_action);

    (void)close_drain(p3, websocket_close_status::normal_closure, "done");
    feed_ok(p3, "\x89\x81\x01\x02\x03\x04q\x88\x80\x05\x06\x07\x08"sv);
    expect_ping(p3, "p");
    expect_close(p3, std::nullopt, "");
    const auto plan = p3.output_plan();
    EXPECT_TRUE(plan.frame_text() == "\x8a\x01p"sv && plan.disposition() == websocket_transport_disposition::end_transport && p3.consume_output(plan.frame_text().size()) == websocket_output_consume_status::drained);
    p3.commit_transport_end();
    EXPECT_EQ(p3.liveness_mode(), websocket_liveness_mode::inactive);

    peer_pair pp1, pp2;
    feed_ok(pp1.srv_, close_drain(pp1.cli_, websocket_close_status::normal_closure, "done"));
    send_ok(pp1.srv_, websocket_opcode::ping, "p");
    close_ok(pp1.srv_, websocket_close_code(4001), "server done");
    expect_close(pp1.srv_, websocket_close_status::normal_closure, "done");
    const auto wire = drain(pp1.srv_);
    ASSERT_EQ(pp1.srv_.output_plan().disposition(), websocket_transport_disposition::end_transport);
    pp1.srv_.commit_transport_end();
    feed_ok(pp1.cli_, std::string_view(wire).substr(0, 1));
    ASSERT_FALSE(pp1.cli_.next_event());
    feed_ok(pp1.cli_, std::string_view(wire).substr(1));
    pp1.cli_.notify_transport_eof();
    expect_ping(pp1.cli_, "p");
    expect_close(pp1.cli_, websocket_close_code(4001), "server done");
    expect_transport_end(pp1.cli_, websocket_termination::local_close);
    EXPECT_EQ(pp1.cli_.output_plan().disposition(), websocket_transport_disposition::end_transport);
    websocket_protocol pong_reader;
    relay(pp1.cli_, pong_reader);
    expect_pong(pong_reader, "p");
    EXPECT_EQ(pp1.cli_.output_plan().size(), 0U);

    send_ok(pp2.srv_, websocket_opcode::text, "part ", {.final_ = false});
    send_ok(pp2.srv_, websocket_opcode::ping, "p");
    send_ok(pp2.srv_, websocket_opcode::text, "two");
    relay(pp2.srv_, pp2.cli_);
    pp2.cli_.notify_transport_eof();
    expect_ping(pp2.cli_, "p");
    expect_message(pp2.cli_, "part two");
    expect_transport_end(pp2.cli_, websocket_termination::eof);
}

TEST(Ruvia, ws_read_eof_preserves_close_reply_until_drained) {
    for (const bool client_first : {false, true}) {
        for (const bool buffered_close : {false, true}) {
            peer_pair p;
            auto &sender = p.init(client_first), &receiver = p.resp(client_first);
            feed_ok(receiver, close_drain(sender, websocket_close_status::normal_closure, "done"));
            if (buffered_close) {
                receiver.notify_transport_eof();
            }
            expect_close(receiver, websocket_close_status::normal_closure, "done");
            if (!buffered_close) {
                feed_ok(sender, receiver.output_plan().frame_text().substr(0, 1));
                ASSERT_EQ(receiver.consume_output(1), websocket_output_consume_status::pending);
                receiver.notify_transport_eof();
            }
            EXPECT_EQ(receiver.consume_output(0), websocket_output_consume_status::pending);
            EXPECT_EQ(receiver.output_plan().disposition(), websocket_transport_disposition::end_transport);
            relay(receiver, sender);
            expect_close(sender, websocket_close_status::normal_closure, "done");
            expect_transport_end(receiver, websocket_termination::peer_close);
            receiver.commit_transport_end();
            EXPECT_EQ(receiver.abort(), websocket_abort_disposition::no_transport_action);
        }
    }
}

TEST(Ruvia, ws_read_eof_preserves_failure_close_until_drained) {
    for (const bool eof_before_error : {false, true}) {
        websocket_protocol receiver;
        feed_ok(receiver, masked_frame(0x81, "\xff") + masked_frame(0x89, "ignored"));
        if (eof_before_error) {
            receiver.notify_transport_eof();
        }
        expect_error(receiver, 1007, websocket_termination::invalid_payload_data);
        constexpr auto close = "\x88\x02\x03\xef"sv;
        if (!eof_before_error) {
            ASSERT_EQ(receiver.output_plan().frame_text().substr(0, 1), close.substr(0, 1));
            ASSERT_EQ(receiver.consume_output(1), websocket_output_consume_status::pending);
            receiver.notify_transport_eof();
        }
        expect_transport_end(receiver, websocket_termination::invalid_payload_data);
        EXPECT_EQ(receiver.output_plan().disposition(), websocket_transport_disposition::end_transport);
        EXPECT_EQ(drain(receiver), eof_before_error ? close : close.substr(1));
    }
}

TEST(Ruvia, ws_read_eof_preserves_required_pong_but_not_later_application_frames) {
    constexpr auto ping = "\0\xff"sv;
    for (const bool client_first : {false, true}) {
        for (const bool buffered_ping : {false, true}) {
            peer_pair p;
            auto &sender = p.init(client_first), &receiver = p.resp(client_first);
            send_ok(receiver, websocket_opcode::text, "before");
            send_relay(sender, receiver, websocket_opcode::ping, ping);
            if (buffered_ping) {
                receiver.notify_transport_eof();
            }
            expect_ping(receiver, ping);
            const auto reply = receiver.output_plan().frame_text();
            ASSERT_GT(reply.size(), 1U);
            feed_ok(sender, reply.substr(0, reply.size() - 1));
            ASSERT_EQ(receiver.consume_output(reply.size() - 1), websocket_output_consume_status::pending);
            if (!buffered_ping) {
                ASSERT_EQ(receiver.submit_borrowed_frame(websocket_opcode::binary, "later"), websocket_frame_submit_status::accepted);
                receiver.notify_transport_eof();
            }
            expect_transport_end(receiver, websocket_termination::eof);
            EXPECT_EQ(receiver.output_plan().disposition(), websocket_transport_disposition::end_transport);
            ASSERT_EQ(receiver.output_plan().size(), 1U);
            relay(receiver, sender);
            expect_message(sender, "before", websocket_opcode::text);
            expect_pong(sender, ping);
            EXPECT_FALSE(sender.message_pending());
            receiver.commit_transport_end();
            EXPECT_EQ(receiver.abort(), websocket_abort_disposition::no_transport_action);
        }
    }
}

TEST(Ruvia, ws_partial_write_acknowledgement_after_output_was_withdrawn) {
    for (const bool aborted : {false, true}) {
        for (const std::size_t written : {1U, 3U}) {
            websocket_protocol sender;
            ASSERT_EQ(sender.submit_borrowed_frame(websocket_opcode::binary, "pending"), websocket_frame_submit_status::accepted);
            const auto size = sender.output_plan().size();
            ASSERT_GT(size, written);
            if (aborted) {
                ASSERT_EQ(sender.abort(), websocket_abort_disposition::abort_transport);
            } else {
                sender.notify_transport_eof();
            }
            EXPECT_EQ(sender.consume_output(size + 1), websocket_output_consume_status::out_of_range);
            EXPECT_EQ(sender.consume_output(written), websocket_output_consume_status::drained);
            EXPECT_EQ(sender.bytes_sent(), written);
            EXPECT_EQ(sender.output_plan().size(), 0U);
            EXPECT_EQ(sender.consume_output(1), websocket_output_consume_status::out_of_range);
            EXPECT_EQ(sender.output_plan().disposition(), aborted ? websocket_transport_disposition::keep_open : websocket_transport_disposition::end_transport);
        }
    }
}

TEST(Ruvia, ws_read_eof_finishes_partially_written_local_close) {
    peer_pair p;
    close_ok(p.cli_, websocket_close_status::normal_closure, "done");
    feed_ok(p.srv_, p.cli_.output_plan().frame_text().substr(0, 1));
    ASSERT_EQ(p.cli_.consume_output(1), websocket_output_consume_status::pending);
    p.cli_.notify_transport_eof();
    expect_transport_end(p.cli_, websocket_termination::eof);
    EXPECT_EQ(p.cli_.output_plan().disposition(), websocket_transport_disposition::end_transport);
    relay(p.cli_, p.srv_);
    expect_close(p.srv_, websocket_close_status::normal_closure, "done");
}

TEST(Ruvia, ws_input_demand_tracks_appends_and_ends_with_the_transport) {
    websocket_protocol receiver;
    feed_ok(receiver, "\x82\x83\0\0\0\0"sv);
    ASSERT_FALSE(receiver.next_event());
    EXPECT_EQ(receiver.needed_input_bytes(), 3U);
    feed_ok(receiver, "a");
    EXPECT_EQ(receiver.needed_input_bytes(), 2U);
    receiver.notify_transport_eof();
    EXPECT_EQ(receiver.needed_input_bytes(), 0U);
    expect_transport_end(receiver, websocket_termination::eof);

    http_io_buffer input;
    websocket_protocol borrowed(input);
    input.append("\x82\x83\0\0\0\0"sv);
    ASSERT_FALSE(borrowed.next_event());
    input.append("abc"sv);
    EXPECT_EQ(borrowed.needed_input_bytes(), 0U);
    expect_message(borrowed, "abc");
}

TEST(Ruvia, ws_read_eof_discards_borrowed_output_on_incomplete_close) {
    const std::string payload = "pending";
    websocket_protocol receiver;
    ASSERT_EQ(receiver.submit_borrowed_frame(websocket_opcode::binary, payload), websocket_frame_submit_status::accepted);
    feed_ok(receiver, "\x88\x82\0\0\0\0\x03"sv);
    receiver.notify_transport_eof();
    // No drain is reported while a buffered frame may still require a reply.
    EXPECT_EQ(receiver.consume_output(0), websocket_output_consume_status::pending);
    EXPECT_EQ(receiver.output_plan().borrowed_payload_text(), payload);
    expect_transport_end(receiver, websocket_termination::eof);
    EXPECT_EQ(receiver.output_plan().disposition(), websocket_transport_disposition::end_transport);
    EXPECT_EQ(receiver.output_plan().size(), 0U);
    EXPECT_EQ(receiver.consume_output(0), websocket_output_consume_status::drained);
}

TEST(Ruvia, ws_client_server_roundtrip_partial_output_and_masking_matrix) {
    mask_source source;
    http_io_buffer sender_in, receiver_in;
    auto sender = client(sender_in, source);
    websocket_protocol receiver(receiver_in, {.receive_message_limit_ = protocol_byte_limit::unlimited(), .send_message_limit_ = protocol_byte_limit::unlimited()});
    const std::string big(65536, '\xff');
    for (unsigned round = 0; round < 3; ++round) {
        send_ok(sender, websocket_opcode::binary, big);
        const std::string wire(sender.output_plan().frame_text());
        EXPECT_TRUE((static_cast<unsigned char>(wire[1]) & 0x80U) != 0U && sender.consume_output(wire.size() + 1) == websocket_output_consume_status::out_of_range && sender.consume_output(1) == websocket_output_consume_status::pending && sender.output_plan().frame_text() == std::string_view(wire).substr(1) && sender.consume_output(wire.size() - 1) == websocket_output_consume_status::drained);
        receiver_in.append(std::string_view(wire).substr(0, 5));
        EXPECT_FALSE(receiver.next_event());
        receiver_in.append(std::string_view(wire).substr(5));
        expect_message(receiver, big);
        const auto reply = send_drain(receiver, websocket_opcode::binary, big);
        EXPECT_EQ(static_cast<unsigned char>(reply[1]) & 0x80U, 0U);
        sender_in.append(reply);
        expect_message(sender, big);
    }
    EXPECT_EQ(source.calls_, 3U);

    for (const std::size_t len : {std::size_t{0}, std::size_t{1}, std::size_t{2}, std::size_t{3}, std::size_t{4}, std::size_t{5}, std::size_t{7}, std::size_t{8}, std::size_t{9}, std::size_t{15}, std::size_t{16}, std::size_t{17}, std::size_t{31}, std::size_t{33}, std::size_t{125}, std::size_t{126}, std::size_t{127}, std::size_t{1021}, std::size_t{65535}, std::size_t{65537}}) {
        std::string payload(len, '\0');
        for (std::size_t i = 0; i < len; ++i) {
            payload[i] = static_cast<char>((i * 31U + len) & 0xFFU);
        }
        const std::size_t hdr = 2 + (len <= 125 ? 0 : (len <= 0xFFFF ? 2 : 8));
        for (std::size_t offset = 0; offset < 8; ++offset) {
            const std::string leading(offset, 'L');
            const auto leading_wire = send_drain(sender, websocket_opcode::binary, leading);
            const auto wire = send_drain(sender, websocket_opcode::binary, payload);
            ASSERT_EQ(wire.size(), hdr + 4 + len);
            bool ok = true;
            for (std::size_t i = 0; i < len; ++i) {
                ok = ok && wire[hdr + 4 + i] == static_cast<char>(payload[i] ^ wire[hdr + (i % 4)]);
            }
            EXPECT_TRUE(ok);
            receiver_in.append(leading_wire + wire);
            expect_message(receiver, leading);
            expect_message(receiver, payload);
        }
    }
}

TEST(Ruvia, ws_close_handshake_client_eof_wait_and_crossed_closes) {
    mask_source source;
    http_io_buffer input, srv_in;
    auto conn = client(input, source);
    websocket_protocol server(srv_in);
    input.append("\002\002ab\211\001p\200\002cd"sv);
    expect_ping(conn, "p");
    const auto pong = drain(conn);
    srv_in.append(pong);
    expect_pong(server, "p");
    expect_message(conn, "abcd");

    input.append(close_drain(server, websocket_close_status::normal_closure, "done"));
    expect_close(conn, websocket_close_status::normal_closure, "done");
    EXPECT_EQ(conn.output_plan().disposition(), websocket_transport_disposition::keep_open);
    const auto close_echo = drain(conn);
    srv_in.append(close_echo);
    expect_close(server, websocket_close_status::normal_closure, "done");
    EXPECT_TRUE(conn.output_plan().disposition() == websocket_transport_disposition::keep_open && conn.liveness_mode() == websocket_liveness_mode::awaiting_peer_eof && conn.feed("x") == websocket_feed_status::accepted);
    input.append(std::string(128 * 1024, 'x'));
    EXPECT_TRUE(!conn.next_event() && input.empty() && input.capacity() <= websocket_retained_buffer_bytes && conn.submit_frame(websocket_opcode::text, "late") == websocket_frame_submit_status::not_open);
    finish_client_eof(conn);
    EXPECT_TRUE(conn.feed("x") == websocket_feed_status::inactive && source.calls_ == 2U && pong.substr(2, 4) != close_echo.substr(2, 4));

    constexpr websocket_compression comp{.enabled_ = true};
    const std::string reason = std::string(120, 'x') + "\xe2\x98\x83", msg_256(256, 'x');
    for (const bool cli_first : {false, true}) {
        peer_pair p(comp);
        auto &init = p.init(cli_first), &resp = p.resp(cli_first);
        const auto code = cli_first ? websocket_close_status::normal_closure : websocket_close_status::going_away;
        const auto req_wire = close_drain(init, code, reason);
        ASSERT_TRUE(req_wire.size() == (cli_first ? 131U : 127U) && static_cast<unsigned char>(req_wire[0]) == 0x88U);
        feed_ok(resp, req_wire);
        expect_close(resp, code, reason);
        EXPECT_EQ(resp.termination(), websocket_termination::peer_close);
        const auto rep_wire = drain(resp);
        ASSERT_TRUE(rep_wire.size() == (cli_first ? 127U : 131U) && static_cast<unsigned char>(rep_wire[0]) == 0x88U);
        feed_ok(init, rep_wire);
        if (cli_first) {
            feed_ok(init, "\x81\x01x"sv);
        }
        expect_close(init, code, reason);
        EXPECT_TRUE(init.termination() == websocket_termination::local_close && init.output_plan().size() == 0U && p.srv_.output_plan().disposition() == websocket_transport_disposition::end_transport && p.cli_.output_plan().disposition() == websocket_transport_disposition::keep_open && p.cli_.liveness_mode() == websocket_liveness_mode::awaiting_peer_eof && !p.cli_.next_event());
        finish_client_eof(p.cli_);
    }

    constexpr auto unmasked_close = "\x88\x00"sv, masked_close = "\x88\x80\x01\x23\x45\x67"sv;
    for (const auto role : {websocket_protocol_role::server, websocket_protocol_role::client}) {
        const bool is_cli = role == websocket_protocol_role::client;
        mask_source masks;
        websocket_protocol c({.compression_ = comp, .role_ = role, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &masks});
        const auto in = is_cli ? unmasked_close : masked_close;
        feed_ok(c, in.substr(0, in.size() - 1));
        EXPECT_TRUE(!c.next_event() && c.output_plan().size() == 0U);
        feed_ok(c, in.substr(in.size() - 1));
        expect_close(c, std::nullopt, "");
        EXPECT_TRUE(c.termination() == websocket_termination::peer_close && drain(c) == (is_cli ? masked_close : unmasked_close));
    }

    for (const bool cli_pending : {false, true}) {
        peer_pair p(comp);
        auto &pending = p.init(cli_pending), &flushed = p.resp(cli_pending);
        const auto p_code = cli_pending ? websocket_close_status::normal_closure : websocket_close_status::going_away, f_code = cli_pending ? websocket_close_status::going_away : websocket_close_status::normal_closure;
        send_ok(pending, websocket_opcode::text, msg_256);
        const auto msg_size = pending.output_plan().size();
        close_ok(pending, p_code, "pending");
        close_ok(flushed, f_code, "flushed");
        const std::string wire(pending.output_plan().frame_text());
        ASSERT_TRUE(wire.size() > msg_size && static_cast<unsigned char>(wire[0]) == 0xc1U && static_cast<unsigned char>(wire[msg_size]) == 0x88U);

        feed_ok(flushed, std::string_view(wire).substr(0, 1));
        ASSERT_EQ(pending.consume_output(1), websocket_output_consume_status::pending);
        relay(flushed, pending);
        expect_close(pending, f_code, "flushed");
        EXPECT_TRUE(pending.termination() == websocket_termination::local_close && pending.output_plan().frame_text() == std::string_view(wire).substr(1) && pending.output_plan().disposition() == (cli_pending ? websocket_transport_disposition::keep_open : websocket_transport_disposition::end_transport));
        relay(pending, flushed);
        expect_close(flushed, p_code, "pending");
        EXPECT_TRUE(flushed.termination() == websocket_termination::local_close && flushed.output_plan().size() == 0U && p.srv_.output_plan().size() == 0U && p.srv_.output_plan().disposition() == websocket_transport_disposition::end_transport);
        p.srv_.commit_transport_end();
        EXPECT_TRUE(p.cli_.liveness_mode() == websocket_liveness_mode::awaiting_peer_eof && p.cli_.output_plan().disposition() == websocket_transport_disposition::keep_open);
        finish_client_eof(p.cli_, websocket_termination::local_close);
    }
}

TEST(Ruvia, ws_local_and_peer_close_drop_in_flight_fragments) {
    constexpr websocket_compression comp{.enabled_ = true};
    for (const bool cli_first : {false, true}) {
        peer_pair p(comp);
        auto &init = p.init(cli_first), &resp = p.resp(cli_first);
        send_relay(resp, init, websocket_opcode::text, "first fragment", {.final_ = false});
        ASSERT_TRUE(!init.next_event() && init.message_pending());
        const auto close_wire = close_drain(init, websocket_close_status::normal_closure, "done");
        send_ok(resp, websocket_opcode::text, "last fragment");
        send_ok(resp, websocket_opcode::ping, "still here");
        relay(resp, init);
        expect_ping(init, "still here");
        const auto pong = drain(init);
        ASSERT_TRUE(!init.message_pending() && !pong.empty() && static_cast<unsigned char>(pong[0]) == 0x8aU);
        feed_ok(resp, close_wire);
        expect_close(resp, websocket_close_status::normal_closure, "done");
        relay(resp, init);
        expect_close(init, websocket_close_status::normal_closure, "done");
        EXPECT_TRUE(init.termination() == websocket_termination::local_close && init.output_plan().size() == 0U && p.srv_.output_plan().disposition() == websocket_transport_disposition::end_transport && p.cli_.liveness_mode() == websocket_liveness_mode::awaiting_peer_eof);
    }
    for (const auto role : {websocket_protocol_role::server, websocket_protocol_role::client}) {
        const bool rx_cli = role == websocket_protocol_role::client;
        receive_budget budget{.limit_ = 128 * 1024};
        websocket_protocol rx({.role_ = role, .mask_key_generator_ = &zero_mask, .receive_storage_ = budget.view()}), tx({.role_ = rx_cli ? websocket_protocol_role::server : websocket_protocol_role::client, .mask_key_generator_ = &zero_mask});
        const std::string frag(32 * 1024, 'f');
        send_relay(tx, rx, websocket_opcode::text, frag, {.final_ = false});
        EXPECT_TRUE(!rx.next_event() && rx.message_pending() && budget.held_ >= frag.size());
        feed_ok(rx, close_drain(tx, websocket_close_status::normal_closure, "done"));
        expect_close(rx, websocket_close_status::normal_closure, "done");
        EXPECT_TRUE(!rx.message_pending() && budget.held_ == 0U);
        relay(rx, tx);
        expect_close(tx, websocket_close_status::normal_closure, "done");
        EXPECT_EQ(rx.liveness_mode(), rx_cli ? websocket_liveness_mode::awaiting_peer_eof : websocket_liveness_mode::inactive);
        if (rx_cli) {
            EXPECT_FALSE(rx.next_event() || rx.message_pending());
            rx.notify_transport_eof();
        }
        EXPECT_EQ(rx.output_plan().disposition(), websocket_transport_disposition::end_transport);
    }
}

TEST(Ruvia, ws_local_close_validates_discarded_fragments_without_retaining_them) {
    for (const bool drain_close : {false, true}) {
        receive_budget budget{.limit_ = 1024};
        websocket_protocol receiver({.receive_storage_ = budget.view()});
        feed_ok(receiver, masked_frame(0x01, std::string(64, 'a')));
        ASSERT_FALSE(receiver.next_event());
        close_ok(receiver, websocket_close_status::normal_closure);
        EXPECT_EQ(budget.held_, 0U);
        budget.limit_ = 0;
        if (drain_close) {
            EXPECT_EQ(drain(receiver), "\x88\x02\x03\xe8"sv);
        }
        feed_ok(receiver, masked_frame(0x00, std::string(64, 'b') + "\xc3"));
        ASSERT_FALSE(receiver.next_event());
        feed_ok(receiver, masked_frame(0x89, "p") + masked_frame(0x80, "\xa9") + masked_frame(0x88, "\x03\xe8"));
        expect_ping(receiver, "p");
        expect_close(receiver, websocket_close_status::normal_closure);
        EXPECT_EQ(drain(receiver), drain_close ? "\x8a\x01p"sv : "\x88\x02\x03\xe8\x8a\x01p"sv);
        expect_transport_end(receiver, websocket_termination::local_close);
    }

    for (const bool oversized : {false, true}) {
        websocket_protocol receiver({.receive_message_limit_ = protocol_byte_limit::limited(3)});
        close_ok(receiver, websocket_close_status::normal_closure);
        feed_ok(receiver, masked_frame(0x01, "a\xc3"));
        ASSERT_FALSE(receiver.next_event());
        feed_ok(receiver, masked_frame(0x80, oversized ? "\xa9z" : "x"));
        expect_error(receiver, oversized ? 1009 : 1007);
    }
}

TEST(Ruvia, ws_fragmentation_utf8_and_interleaved_controls) {
    peer_pair base;
    send_ok(base.srv_, websocket_opcode::text, "ab", {.final_ = false});
    EXPECT_TRUE(base.srv_.submit_frame(websocket_opcode::binary, "x") == websocket_frame_submit_status::message_in_progress && base.srv_.submit_frame(websocket_opcode::ping, "p", {.final_ = false}) == websocket_frame_submit_status::invalid_opcode);
    send_ok(base.srv_, websocket_opcode::ping, "p");
    send_ok(base.srv_, websocket_opcode::text, "\xC3", {.final_ = false});
    const std::string tail("\251cd");
    ASSERT_TRUE(base.srv_.submit_borrowed_frame(websocket_opcode::text, tail) == websocket_frame_submit_status::accepted && base.srv_.output_plan().borrowed_payload_text() == tail);
    send_ok(base.srv_, websocket_opcode::binary, "z");
    const auto wire = drain(base.srv_);
    EXPECT_TRUE(base.srv_.output_plan().borrowed_payload_text().empty() && wire == "\001\002ab\211\001p\000\001\xC3\200\003\251cd\202\001z"sv);
    feed_ok(base.cli_, wire);
    expect_ping(base.cli_, "p");
    expect_message(base.cli_, "ab\xC3\251cd");
    expect_message(base.cli_, "z");

    for (const bool masked : {false, true}) {
        peer_pair p;
        auto &tx = p.init(masked), &rx = p.resp(masked);
        const auto step = [&](websocket_opcode op, std::string_view data, unsigned first_byte, websocket_frame_options opts = {}) {
            const auto w = send_drain(tx, op, data, opts);
            ASSERT_TRUE(w.size() == 2U + (masked ? 4U : 0U) + data.size() && static_cast<unsigned char>(w[0]) == first_byte && static_cast<unsigned char>(w[1]) == ((masked ? 0x80U : 0U) | data.size()));
            feed_ok(rx, std::string_view(w).substr(0, w.size() - 1));
            EXPECT_FALSE(rx.next_event());
            feed_ok(rx, std::string_view(w).substr(w.size() - 1));
        };
        for (const auto op : {websocket_opcode::text, websocket_opcode::binary}) {
            ASSERT_NO_FATAL_FAILURE(step(op, {}, 0x80U | static_cast<unsigned>(op)));
            expect_message(rx, "", op);
        }
        ASSERT_NO_FATAL_FAILURE(step(websocket_opcode::text, {}, 0x01, {.final_ = false}));
        EXPECT_TRUE(!rx.next_event() && rx.message_pending());
        ASSERT_NO_FATAL_FAILURE(step(websocket_opcode::text, {}, 0x80));
        expect_message(rx, "", websocket_opcode::text);
        EXPECT_FALSE(rx.message_pending());

        ASSERT_NO_FATAL_FAILURE(step(websocket_opcode::text, "\xF0", 0x01, {.final_ = false}));
        EXPECT_FALSE(rx.next_event());
        ASSERT_NO_FATAL_FAILURE(step(websocket_opcode::ping, "p", 0x89));
        expect_ping(rx, "p");
        const auto pong = drain(rx);
        ASSERT_TRUE(rx.message_pending() && pong.size() >= 2U && static_cast<unsigned char>(pong[1]) == (masked ? 0x01U : 0x81U));
        feed_ok(tx, pong);
        expect_pong(tx, "p");
        for (const auto part : {"\x9F"sv, ""sv, "\x99"sv}) {
            ASSERT_NO_FATAL_FAILURE(step(websocket_opcode::text, part, 0x00, {.final_ = false}));
            EXPECT_FALSE(rx.next_event());
        }
        ASSERT_NO_FATAL_FAILURE(step(websocket_opcode::pong, "q", 0x8A));
        expect_pong(rx, "q");
        EXPECT_EQ(rx.output_plan().size(), 0U);
        ASSERT_NO_FATAL_FAILURE(step(websocket_opcode::text, "\x82", 0x80));
        expect_message(rx, "\xF0\x9F\x99\x82", websocket_opcode::text);
        EXPECT_FALSE(rx.message_pending() || rx.next_event());
    }

    constexpr auto init_text = "caf\xc3\xa9"sv, resp_text = "hello \xf0\x9f\x99\x82"sv, reason = "termin\xc3\xa9 \xe2\x98\x83"sv;
    for (const bool cli_first : {false, true}) {
        peer_pair p;
        auto &init = p.init(cli_first), &resp = p.resp(cli_first);
        send_ok(init, websocket_opcode::text, init_text.substr(0, 4), {.final_ = false});
        send_ok(resp, websocket_opcode::text, resp_text.substr(0, 8), {.final_ = false});
        send_ok(init, websocket_opcode::ping, "request");
        send_ok(resp, websocket_opcode::ping, "response");
        relay(init, resp);
        relay(resp, init);
        expect_ping(resp, "request");
        expect_ping(init, "response");
        relay(resp, init);
        relay(init, resp);
        expect_pong(init, "request");
        expect_pong(resp, "response");
        EXPECT_TRUE(init.message_pending() && resp.message_pending());

        send_relay(resp, init, websocket_opcode::text, resp_text.substr(8));
        expect_message(init, resp_text, websocket_opcode::text);
        EXPECT_TRUE(!init.message_pending() && resp.message_pending());
        send_ok(init, websocket_opcode::text, init_text.substr(4));
        close_ok(init, websocket_close_status::normal_closure, reason);
        relay(init, resp);
        expect_message(resp, init_text, websocket_opcode::text);
        expect_close(resp, websocket_close_status::normal_closure, reason);
        EXPECT_FALSE(resp.message_pending());
        relay(resp, init);
        expect_close(init, websocket_close_status::normal_closure, reason);
        EXPECT_TRUE(init.termination() == websocket_termination::local_close && resp.termination() == websocket_termination::peer_close && p.srv_.output_plan().disposition() == websocket_transport_disposition::end_transport && p.cli_.output_plan().disposition() == websocket_transport_disposition::keep_open && p.cli_.liveness_mode() == websocket_liveness_mode::awaiting_peer_eof);
        p.srv_.commit_transport_end();
        finish_client_eof(p.cli_);
        EXPECT_EQ(p.srv_.liveness_mode(), websocket_liveness_mode::inactive);
    }
}

TEST(Ruvia, ws_split_utf8_must_fit_before_committing_a_fragment) {
    websocket_protocol sender({.send_message_limit_ = protocol_byte_limit::limited(5)});
    send_ok(sender, websocket_opcode::text, "x", {.final_ = false});
    EXPECT_EQ(sender.submit_borrowed_frame(websocket_opcode::text, "a\xf0", {.final_ = false}), websocket_frame_submit_status::message_too_large);
    send_ok(sender, websocket_opcode::text, "\xf0", {.final_ = false});
    send_ok(sender, websocket_opcode::text, "\x9f\x99\x82");
    EXPECT_EQ(drain(sender), "\x01\x01x\x00\x01\xf0\x80\x03\x9f\x99\x82"sv);
}

TEST(Ruvia, ws_split_utf8_must_fit_before_waiting_for_a_continuation) {
    for (const bool split : {false, true}) {
        for (const auto limit : {4U, 5U}) {
            websocket_protocol receiver({.receive_message_limit_ = protocol_byte_limit::limited(limit)});
            feed_ok(receiver, masked_frame(0x01, "x"));
            if (split) {
                ASSERT_FALSE(receiver.next_event());
            }
            feed_ok(receiver, masked_frame(0x00, "\xf0\x9f") + masked_frame(0x89, "p"));
            if (limit == 4) {
                expect_error(receiver, 1009, websocket_termination::message_too_large);
                EXPECT_EQ(drain(receiver), "\x88\x02\x03\xf1"sv);
            } else {
                expect_ping(receiver, "p");
                feed_ok(receiver, masked_frame(0x80, "\x99\x82"));
                expect_message(receiver, "x\xf0\x9f\x99\x82", websocket_opcode::text);
            }
        }
    }
}

TEST(Ruvia, ws_final_continuation_must_have_room_for_split_utf8) {
    for (const bool masked : {false, true}) {
        peer_pair p;
        auto& receiver = p.resp(masked);
        feed_ok(receiver, masked ? masked_frame(0x01, "\xf0") : std::string("\x01\x01\xf0"));
        ASSERT_FALSE(receiver.next_event());
        feed_ok(receiver, masked ? "\x80\x82"sv : "\x80\x02"sv);
        expect_error(receiver, 1007, websocket_termination::invalid_payload_data);
        relay(receiver, p.init(masked));
        expect_close(p.init(masked), websocket_close_code(1007));
    }
}

TEST(Ruvia, ws_invalid_utf8_fragment_fails_before_interleaved_control) {
    websocket_protocol receiver;
    feed_ok(receiver, masked_frame(0x01, "\xed"));
    ASSERT_FALSE(receiver.next_event());
    // ED A0 cannot start a Unicode scalar, even with more fragments to come.
    feed_ok(receiver, masked_frame(0x00, "\xa0") + masked_frame(0x89, "ping"));
    expect_error(receiver, 1007, websocket_termination::invalid_payload_data);
    EXPECT_EQ(drain(receiver), "\x88\x02\x03\xef"sv);
    expect_transport_end(receiver);
}

TEST(Ruvia, ws_ping_unsolicited_pong_and_wire_byte_accounting) {
    constexpr auto first_text = "first"sv, second_text = "second"sv, prior_text = "prior"sv, queued_text = "queued"sv;
    constexpr auto unsolicited = "\x93\x00"sv, ping_payload = "\xff\x00\x81\x2c\xfe"sv;
    for (const bool cli_first : {false, true}) {
        peer_pair p;
        auto &init = p.init(cli_first), &resp = p.resp(cli_first);
        const auto init_hdr = cli_first ? 6U : 2U, resp_hdr = cli_first ? 2U : 6U;
        const auto sent_base = resp_hdr + prior_text.size(), queued_size = resp_hdr + queued_text.size();

        send_relay(resp, init, websocket_opcode::text, prior_text);
        expect_message(init, prior_text, websocket_opcode::text);
        EXPECT_TRUE(resp.bytes_sent() == sent_base && init.bytes_received() == sent_base);

        send_ok(resp, websocket_opcode::text, queued_text);
        send_ok(init, websocket_opcode::text, first_text);
        send_ok(init, websocket_opcode::pong, unsolicited);
        send_ok(init, websocket_opcode::text, second_text);
        send_ok(init, websocket_opcode::ping, ping_payload);
        const auto wire = drain(init);
        const auto rx_base = 3 * init_hdr + first_text.size() + unsolicited.size() + second_text.size();
        ASSERT_EQ(wire.size(), rx_base + init_hdr + ping_payload.size());
        feed_ok(resp, std::string_view(wire).substr(0, wire.size() - 1));

        expect_message(resp, first_text, websocket_opcode::text);
        EXPECT_EQ(resp.bytes_received(), init_hdr + first_text.size());
        expect_pong(resp, unsolicited);
        EXPECT_TRUE(resp.bytes_received() == 2 * init_hdr + first_text.size() + unsolicited.size() && resp.output_plan().size() == queued_size);
        expect_message(resp, second_text, websocket_opcode::text);
        EXPECT_TRUE(!resp.next_event() && resp.bytes_received() == rx_base && resp.output_plan().size() == queued_size);

        feed_ok(resp, std::string_view(wire).substr(wire.size() - 1));
        expect_ping(resp, ping_payload);
        EXPECT_TRUE(resp.bytes_received() == wire.size() && resp.bytes_sent() == sent_base);
        const auto reply = drain(resp);
        ASSERT_TRUE(reply.size() == queued_size + resp_hdr + ping_payload.size() && static_cast<unsigned char>(reply[queued_size]) == 0x8aU && static_cast<unsigned char>(reply[queued_size + 1]) == ((cli_first ? 0U : 0x80U) | ping_payload.size()) && resp.bytes_sent() == sent_base + reply.size());
        feed_ok(init, reply);
        expect_message(init, queued_text, websocket_opcode::text);
        EXPECT_EQ(init.bytes_received(), sent_base + queued_size);
        expect_pong(init, ping_payload);
        EXPECT_TRUE(init.bytes_received() == sent_base + reply.size() && !init.next_event() && init.output_plan().size() == 0U);
    }

    peer_pair p;
    EXPECT_TRUE(p.cli_.termination() == websocket_termination::none && p.srv_.termination() == websocket_termination::none);
    send_ok(p.cli_, websocket_opcode::text, "hello");
    EXPECT_EQ(p.cli_.bytes_sent(), 0U);
    const auto text = drain(p.cli_);
    feed_ok(p.srv_, std::string_view(text).substr(0, 4));
    EXPECT_TRUE(text.size() == 11U && p.cli_.bytes_sent() == 11U && !p.srv_.next_event() && p.srv_.bytes_received() == 0U);
    feed_ok(p.srv_, std::string_view(text).substr(4));
    expect_message(p.srv_, "hello");
    EXPECT_EQ(p.srv_.bytes_received(), 11U);
    send_relay(p.srv_, p.cli_, websocket_opcode::ping, "abc");
    expect_ping(p.cli_, "abc");
    relay(p.cli_, p.srv_);
    expect_pong(p.srv_, "abc");
    feed_ok(p.srv_, close_drain(p.cli_, websocket_close_status::normal_closure));
    expect_close(p.srv_, websocket_close_status::normal_closure, "");
    EXPECT_TRUE(p.srv_.termination() == websocket_termination::peer_close && p.cli_.termination() == websocket_termination::none);
    relay(p.srv_, p.cli_);
    expect_close(p.cli_, websocket_close_status::normal_closure, "");
    EXPECT_TRUE(p.cli_.termination() == websocket_termination::local_close && p.cli_.bytes_sent() == 28U && p.srv_.bytes_received() == 28U && p.srv_.bytes_sent() == 9U && p.cli_.bytes_received() == 9U);
    p.srv_.commit_transport_end();
    p.cli_.notify_transport_eof();
    EXPECT_TRUE(p.srv_.abort(websocket_termination::io_error) == websocket_abort_disposition::no_transport_action && p.srv_.termination() == websocket_termination::peer_close && p.cli_.abort(websocket_termination::timeout) == websocket_abort_disposition::abort_transport && p.cli_.termination() == websocket_termination::local_close);
}

TEST(Ruvia, ws_frame_errors_entropy_termination_and_non_minimal_lengths) {
    http_io_buffer dummy;
    EXPECT_THROW((void)websocket_protocol(dummy, {.role_ = websocket_protocol_role::client}), std::exception);
    EXPECT_THROW((void)websocket_protocol(dummy, {.role_ = static_cast<websocket_protocol_role>(255)}), std::exception);

    peer_pair p, eof_p;
    p.masks_.fail_ = true;
    EXPECT_THROW((void)p.cli_.submit_frame(websocket_opcode::binary, "x"), std::exception);
    EXPECT_TRUE(p.cli_.output_plan().frame_text().empty() && p.cli_.abort() == websocket_abort_disposition::abort_transport && p.cli_.abort() == websocket_abort_disposition::no_transport_action);

    eof_p.cli_.notify_transport_eof();
    EXPECT_EQ(eof_p.cli_.termination(), websocket_termination::eof);
    (void)eof_p.cli_.abort(websocket_termination::timeout);
    expect_transport_end(eof_p.cli_, websocket_termination::eof);
    eof_p.cli_.commit_transport_end();
    EXPECT_EQ(eof_p.cli_.liveness_mode(), websocket_liveness_mode::inactive);
    for (const auto cause : {websocket_termination::none, websocket_termination::aborted, websocket_termination::timeout, websocket_termination::io_error}) {
        websocket_protocol c;
        EXPECT_EQ(c.abort(cause), websocket_abort_disposition::abort_transport);
        c.notify_transport_eof();
        EXPECT_EQ(c.termination(), cause == websocket_termination::none ? websocket_termination::aborted : cause);
    }

    struct error_case final {
        websocket_protocol_role role_;
        std::string_view wire_;
        std::uint16_t code_;
        websocket_termination term_;
        protocol_byte_limit limit_{protocol_byte_limit::unlimited()};
    };
    for (const auto& c : std::array{error_case{websocket_protocol_role::server, "\x81\x01x"sv, 1002, websocket_termination::protocol_error}, error_case{websocket_protocol_role::client, "\x81\x83\x01\x23\x45\x67\x63\x42\x21"sv, 1002, websocket_termination::protocol_error}, error_case{websocket_protocol_role::server, "\x80\x80\0\0\0\0"sv, 1002, websocket_termination::protocol_error}, error_case{websocket_protocol_role::server, "\x01\x80\0\0\0\0\x82\x80\0\0\0\0"sv, 1002, websocket_termination::protocol_error}, error_case{websocket_protocol_role::client, "\x81\x01\xff"sv, 1007, websocket_termination::invalid_payload_data}, error_case{websocket_protocol_role::client, "\x82\003abc"sv, 1009, websocket_termination::message_too_large, protocol_byte_limit::limited(2)}}) {
        websocket_protocol rx({.receive_message_limit_ = c.limit_, .send_message_limit_ = c.limit_, .role_ = c.role_, .mask_key_generator_ = &zero_mask});
        feed_ok(rx, c.wire_);
        expect_error(rx, c.code_, c.term_);
        if (c.wire_ == "\x81\x01x"sv) {
            rx.notify_transport_eof();
            EXPECT_TRUE(rx.bytes_received() == 0U && rx.termination() == websocket_termination::protocol_error);
        }
    }

    for (const auto wire : {"\x81\xfe\x00\x05\0\0\0\0hello"sv, "\x81\xff\0\0\0\0\0\0\0\x05\0\0\0\0hello"sv, "\x89\xfe\x00\x02\0\0\0\0hi"sv}) {
        websocket_protocol server;
        feed_ok(server, wire);
        expect_error(server, 1002, websocket_termination::protocol_error);
        EXPECT_EQ(drain(server), "\x88\x02\x03\xea"sv);
    }

    // Stop at the first prefix that cannot encode a minimal length.
    for (const auto header : {"\x82\x7e\x00\x7d"sv, "\x82\x7f\0\0\0\0\0\0"sv}) {
        websocket_protocol client_rx({.role_ = websocket_protocol_role::client, .mask_key_generator_ = &zero_mask});
        feed_ok(client_rx, header.substr(0, header.size() - 1));
        ASSERT_FALSE(client_rx.next_event());
        feed_ok(client_rx, header.substr(header.size() - 1));
        expect_error(client_rx, 1002, websocket_termination::protocol_error);
    }
    websocket_protocol nonminimal({.role_ = websocket_protocol_role::client, .mask_key_generator_ = &zero_mask});
    feed_ok(nonminimal, "\x82\x7f\0\0\0\0\0\0\xff\xff"sv);
    expect_error(nonminimal, 1002, websocket_termination::protocol_error);

    websocket_protocol minimal({.role_ = websocket_protocol_role::client, .mask_key_generator_ = &zero_mask});
    feed_ok(minimal, "\x82\x7f\0\0\0\0\0\x01"sv);
    ASSERT_FALSE(minimal.next_event());
    feed_ok(minimal, "\0\0"sv);
    ASSERT_FALSE(minimal.next_event());
    EXPECT_EQ(minimal.needed_input_bytes(), 65536U);
}

TEST(Ruvia, ws_rejects_invalid_first_octet_without_waiting_for_length) {
    for (const auto first : {"\x83"sv, "\x8b"sv, "\xa1"sv, "\xc2"sv, "\x09"sv, "\x80"sv}) {
        websocket_protocol receiver;
        feed_ok(receiver, first);
        expect_error(receiver, 1002, websocket_termination::protocol_error);
        EXPECT_EQ(drain(receiver), "\x88\x02\x03\xea"sv);
        expect_transport_end(receiver);
    }

    websocket_protocol receiver({.compression_ = {.enabled_ = true}, .role_ = websocket_protocol_role::client, .mask_key_generator_ = &zero_mask});
    feed_ok(receiver, "\x41"sv);
    ASSERT_FALSE(receiver.next_event());
    feed_ok(receiver, "\x00\x80"sv);
    ASSERT_FALSE(receiver.next_event());
    feed_ok(receiver, "\x01\x00"sv);
    expect_message(receiver, "", websocket_opcode::text);
    feed_ok(receiver, "\xc9"sv);
    expect_error(receiver, 1002, websocket_termination::protocol_error);
}

TEST(Ruvia, ws_rejects_impossible_data_headers_before_payload) {
    // No masking key, extended length or payload is needed to detect an
    // orphan continuation or a second message inside a fragmented one.
    for (const auto header : {"\x80\x81"sv, "\x00\xfe"sv, "\x82\xff\x80"sv}) {
        websocket_protocol receiver;
        feed_ok(receiver, header);
        expect_error(receiver, 1002, websocket_termination::protocol_error);
        EXPECT_EQ(drain(receiver), "\x88\x02\x03\xea"sv);
    }

    for (const bool split : {false, true}) {
        for (const auto header : {"\x81\x7e"sv, "\x02\x01"sv, "\x80\x02"sv}) {
            websocket_protocol receiver({.receive_message_limit_ = protocol_byte_limit::limited(3), .role_ = websocket_protocol_role::client, .mask_key_generator_ = &zero_mask});
            feed_ok(receiver, "\x01\x02hi"sv);
            if (split) {
                ASSERT_FALSE(receiver.next_event());
            }
            feed_ok(receiver, header);
            if (header == "\x80\x02"sv) {
                expect_error(receiver, 1009, websocket_termination::message_too_large);
            } else {
                expect_error(receiver, 1002, websocket_termination::protocol_error);
            }
            EXPECT_EQ(receiver.bytes_received(), 4U);
        }
    }
}

TEST(Ruvia, ws_extended_length_prefix_respects_remaining_message_budget) {
    for (const auto prefix : {"\x82\xfe\x01"sv, "\x82\xff"sv}) {
        websocket_protocol receiver({.receive_message_limit_ = protocol_byte_limit::limited(255)});
        feed_ok(receiver, prefix.substr(0, prefix.size() - 1));
        ASSERT_FALSE(receiver.next_event());
        feed_ok(receiver, prefix.substr(prefix.size() - 1));
        expect_error(receiver, 1009, websocket_termination::message_too_large);
        EXPECT_EQ(drain(receiver), "\x88\x02\x03\xf1"sv);
    }

    // The marker alone requires at least 65536 bytes in addition to
    // the first fragment. Equality must still allow completion.
    for (const auto limit : {65536U, 65537U}) {
        websocket_protocol receiver({.receive_message_limit_ = protocol_byte_limit::limited(limit)});
        feed_ok(receiver, masked_frame(0x02, "x") + "\x80\xff");
        if (limit == 65536U) {
            expect_error(receiver, 1009, websocket_termination::message_too_large);
        } else {
            ASSERT_FALSE(receiver.next_event());
            feed_ok(receiver, "\0\0\0\0\0\x01\0"sv);
            ASSERT_FALSE(receiver.next_event());
            feed_ok(receiver, "\0"sv);
            ASSERT_FALSE(receiver.next_event());
            EXPECT_EQ(receiver.needed_input_bytes(), 65536U + 4U);
        }
    }
}

TEST(Ruvia, ws_empty_fragment_still_requires_continuation_at_message_limit) {
    websocket_protocol receiver({.receive_message_limit_ = protocol_byte_limit::limited(1)});
    feed_ok(receiver, masked_frame(0x01, "") + masked_frame(0x00, "a") + masked_frame(0x89, "ping"));
    expect_ping(receiver, "ping");
    feed_ok(receiver, masked_frame(0x80, ""));
    expect_message(receiver, "a");
    feed_ok(receiver, masked_frame(0x01, "") + masked_frame(0x81, "b"));
    expect_error(receiver, 1002, websocket_termination::protocol_error);
}

TEST(Ruvia, ws_control_header_rejects_fragmentation_and_one_byte_close) {
    websocket_frame_header_bytes header{};
    constexpr auto close = static_cast<std::uint8_t>(websocket_opcode::close);
    for (const auto length : {0U, 2U, 125U}) {
        ASSERT_EQ(encode_websocket_frame_header(header, close, length, {}), 2U);
        EXPECT_EQ(header[1], static_cast<std::byte>(length));
    }
    const auto before = header;
    EXPECT_EQ(encode_websocket_frame_header(header, close, 1, {}), 0U);
    EXPECT_EQ(header, before);
    for (const auto opcode : {websocket_opcode::close, websocket_opcode::ping, websocket_opcode::pong}) {
        const auto bits = static_cast<std::uint8_t>(opcode);
        EXPECT_FALSE(decode_websocket_frame_start(static_cast<std::byte>(bits), std::byte{0}, {}));
        EXPECT_EQ(encode_websocket_frame_header(header, bits, 0, {.final_ = false}), 0U);
        const auto first = static_cast<std::byte>(0x80U | bits);
        EXPECT_TRUE(decode_websocket_frame_start(first, std::byte{0}, {}));
        EXPECT_TRUE(decode_websocket_frame_start(first, std::byte{125}, {}));
        EXPECT_EQ(decode_websocket_frame_start(first, std::byte{1}, {}).has_value(), opcode != websocket_opcode::close);
        EXPECT_FALSE(decode_websocket_frame_start(first, std::byte{126}, {}));
        EXPECT_FALSE(decode_websocket_frame_start(first, std::byte{0xff}, {.masking_ = websocket_frame_masking::masked}));
    }

    // Reject the header alone, without waiting for an impossible body or masking key.
    for (const auto wire : {"\x88\x81"sv, "\x09\xfe"sv, "\x08\xff"sv, "\x0a\xfe"sv, "\x88\xff"sv, "\x89\xfe"sv, "\x8a\xff"sv}) {
        websocket_protocol receiver;
        feed_ok(receiver, wire);
        expect_error(receiver, 1002, websocket_termination::protocol_error);
        EXPECT_EQ(drain(receiver), "\x88\x02\x03\xea"sv);
    }
}

TEST(Ruvia, ws_close_rejects_only_impossible_status_prefixes_before_the_low_octet) {
    for (const auto wire : {"\x88\x02\x02"sv, "\x88\x02\x04"sv, "\x88\x02\x0a"sv, "\x88\x02\x14"sv, "\x88\x82\x01\x00\x00\x00\x03"sv}) {
        peer_pair p;
        auto& receiver = p.resp(wire.size() == 7);
        feed_ok(receiver, wire);
        expect_error(receiver, 1002, websocket_termination::protocol_error);
    }

    // Mask ff turns the otherwise impossible f4 into 0b (3000).
    websocket_protocol server;
    feed_ok(server, "\x88\x82\xff\x00\x00\x00\xf4"sv);
    ASSERT_FALSE(server.next_event());
    EXPECT_EQ(server.needed_input_bytes(), 1U);
    feed_ok(server, "\xb8"sv);
    expect_close(server, websocket_close_code(3000));

    peer_pair p;
    feed_ok(p.cli_, "\x88\x02\x13"sv);
    ASSERT_FALSE(p.cli_.next_event());
    feed_ok(p.cli_, "\x87"sv);
    expect_close(p.cli_, websocket_close_code(4999));
}

TEST(Ruvia, ws_close_status_is_checked_before_waiting_for_the_reason) {
    for (const bool masked : {false, true}) {
        peer_pair p;
        auto& receiver = p.resp(masked);
        // Mask 00 05 turns wire 1000 into the reserved code 1005.
        const auto prefix = masked ? "\x88\x83\x00\x05\x00\x00\x03\xe8"sv : "\x88\x03\x03\xed"sv;
        feed_ok(receiver, prefix.substr(0, prefix.size() - 1));
        ASSERT_FALSE(receiver.next_event());
        feed_ok(receiver, prefix.substr(prefix.size() - 1));
        expect_error(receiver, 1002, websocket_termination::protocol_error);
        relay(receiver, p.init(masked));
        expect_close(p.init(masked), websocket_close_code(1002));
    }

    // Conversely, a masked 1000 can look like 1005 before unmasking.
    websocket_protocol server;
    feed_ok(server, "\x88\x83\x00\x05\x00\x00\x03\xed"sv);
    ASSERT_FALSE(server.next_event());
    EXPECT_EQ(server.needed_input_bytes(), 1U);
    feed_ok(server, "x");
    expect_close(server, websocket_close_status::normal_closure, "x");
}

TEST(Ruvia, ws_close_reason_rejects_impossible_utf8_before_frame_end) {
    // ED A0 starts a surrogate; F0 cannot fit in a two-byte reason.
    for (const auto prefix : {"\x88\x05\x03\xe8\xed\xa0"sv, "\x88\x04\x03\xe8\xf0"sv}) {
        peer_pair p;
        feed_ok(p.cli_, prefix);
        expect_error(p.cli_, 1007, websocket_termination::invalid_payload_data);
        relay(p.cli_, p.srv_);
        expect_close(p.srv_, websocket_close_code(1007));
    }

    // Mask 00 05 80 01 hides both the status and the partial scalar.
    for (const bool valid : {false, true}) {
        websocket_protocol server;
        feed_ok(server, "\x88\x85\x00\x05\x80\x01\x03\xed\x6d"sv);
        ASSERT_FALSE(server.next_event());
        feed_ok(server, valid ? "\x9e"sv : "\xa1"sv);
        if (valid) {
            ASSERT_FALSE(server.next_event());
            feed_ok(server, "\xbf"sv);
            expect_close(server, websocket_close_status::normal_closure, "\xed\x9f\xbf"sv);
        } else {
            expect_error(server, 1007, websocket_termination::invalid_payload_data);
        }
    }
}

TEST(Ruvia, ws_invalid_peer_close_stops_before_following_ping) {
    // RFC 6455 §7.4.1: 1005, 1006 and 1015 are local-only status codes.
    for (const auto payload : {"\x03\xed"sv, "\x03\xee"sv, "\x03\xf7"sv}) {
        websocket_protocol receiver;
        feed_ok(receiver, masked_frame(0x88, payload) + masked_frame(0x89, "ignored"));
        expect_error(receiver, 1002, websocket_termination::protocol_error);
        EXPECT_EQ(drain(receiver), "\x88\x02\x03\xea"sv);
        expect_transport_end(receiver);
    }

    // A valid code followed by a truncated UTF-8 reason is a payload error.
    websocket_protocol receiver;
    feed_ok(receiver, masked_frame(0x88, "\x03\xe8\xe2\x82"sv) + masked_frame(0x89, "ignored"));
    expect_error(receiver, 1007, websocket_termination::invalid_payload_data);
    EXPECT_EQ(drain(receiver), "\x88\x02\x03\xef"sv);
    expect_transport_end(receiver);
}

TEST(Ruvia, ws_frame_reader_preserves_rejected_masked_close) {
    // Mask 00 05 80 00 hides both a valid 1000 and an invalid UTF-8 reason.
    constexpr auto wire = "\x88\x83\x00\x05\x80\x00\x03\xed\x7f"sv;
    http_io_buffer input;
    input.append(wire);
    std::size_t pending = 0;
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto read = websocket_try_read_frame(input, pending, protocol_byte_limit::unlimited(), {.masking_ = websocket_frame_masking::masked});
        const auto* failure = read.get_if<websocket_frame_read_failure>();
        ASSERT_NE(failure, nullptr);
        EXPECT_EQ(failure->error(), websocket_protocol_failure::invalid_payload_data);
        EXPECT_EQ(std::string_view(input.data(), input.size()), wire);
    }
}

TEST(Ruvia, ws_frame_reader_rejects_server_1010_before_the_close_reason) {
    for (const auto wire : {"\x88\x03\x03\xf2"sv, "\x88\x03\x03\xf2\xff"sv}) {
        http_io_buffer input;
        input.append(wire);
        std::size_t pending = 0;
        const auto read = websocket_try_read_frame(input, pending, protocol_byte_limit::unlimited(), {.masking_ = websocket_frame_masking::unmasked});
        const auto* failure = read.get_if<websocket_frame_read_failure>();
        ASSERT_NE(failure, nullptr);
        EXPECT_EQ(failure->error(), websocket_protocol_failure::protocol_error);
    }
}

TEST(Ruvia, ws_client_rejects_server_use_of_mandatory_extension_close) {
    // RFC 6455 §7.4.1: only the client can report a missing extension.
    for (const bool already_closing : {false, true}) {
        peer_pair p;
        if (already_closing) {
            close_ok(p.cli_, websocket_close_status::normal_closure);
        }
        feed_ok(p.cli_, "\x88\x02\x03\xf2\x89\x01p"sv);
        expect_error(p.cli_, 1002, websocket_termination::protocol_error);
        EXPECT_EQ(p.cli_.output_plan().disposition(), websocket_transport_disposition::end_transport);
        const auto reply = drain(p.cli_);
        ASSERT_EQ(reply.size(), 8U);  // One masked Close with just the status code.
        feed_ok(p.srv_, reply);
        expect_close(p.srv_, already_closing ? websocket_close_status::normal_closure : websocket_close_code(1002));
        expect_transport_end(p.cli_);
    }
}

TEST(Ruvia, ws_interleaved_ping_is_answered_before_reassembly_budget_close) {
    receive_budget budget{.limit_ = 0};
    websocket_protocol receiver({.receive_storage_ = budget.view()});
    // The first fragment fits in the input buffer, but cannot be retained
    // across a control event. Only the Ping already received gets a Pong.
    feed_ok(receiver, masked_frame(0x02, std::string(64, 'a')) + masked_frame(0x89, "p") + masked_frame(0x89, "later"));
    expect_error(receiver, 1009, websocket_termination::message_too_large);
    EXPECT_EQ(drain(receiver), "\x8a\x01p\x88\x02\x03\xf1"sv);
    expect_transport_end(receiver);
}

TEST(Ruvia, ws_read_eof_discards_unfinishable_fragments_without_a_size_error) {
    for (const bool with_ping : {false, true}) {
        receive_budget budget{.limit_ = 0};
        websocket_protocol receiver({.receive_storage_ = budget.view()});
        feed_ok(receiver, masked_frame(0x02, std::string(64, 'a')));
        if (with_ping) {
            feed_ok(receiver, masked_frame(0x89, "p"));
        }
        receiver.notify_transport_eof();
        if (with_ping) {
            expect_ping(receiver, "p");
        }
        expect_transport_end(receiver, websocket_termination::eof);
        EXPECT_EQ(drain(receiver), with_ping ? "\x8a\x01p"sv : ""sv);
    }
}

TEST(Ruvia, ws_eof_keeps_buffered_fragments_across_interleaved_controls) {
    const std::string prefix(64, 'a');
    for (const bool complete : {false, true}) {
        receive_budget budget{.limit_ = 0};
        http_io_buffer input;
        websocket_protocol receiver(input, {.receive_storage_ = budget.view()});
        input.append(masked_frame(0x02, prefix) + masked_frame(0x89, "p") + masked_frame(0x8a, "q"));
        if (complete) {
            input.append(masked_frame(0x80, "tail"));
        }
        input.append(masked_frame(0x88, "\x03\xe8"));
        const auto wire_bytes = input.size();
        receiver.notify_transport_eof();
        expect_ping(receiver, "p");
        expect_pong(receiver, "q");
        if (complete) {
            expect_message(receiver, prefix + "tail", websocket_opcode::binary);
        }
        expect_close(receiver, websocket_close_status::normal_closure);
        expect_transport_end(receiver, websocket_termination::peer_close);
        EXPECT_EQ(receiver.bytes_received(), wire_bytes);
        EXPECT_EQ(drain(receiver), "\x8a\x01p\x88\x02\x03\xe8"sv);
    }
}

TEST(Ruvia, ws_retained_prefix_does_not_hide_a_terminal_control_frame) {
    for (const bool ping : {false, true}) {
        receive_budget budget{.limit_ = 0};
        websocket_protocol receiver({.receive_storage_ = budget.view()});
        feed_ok(receiver, masked_frame(0x02, "a"));
        ASSERT_FALSE(receiver.next_event());
        feed_ok(receiver, masked_frame(0x00, std::string(64, 'b')) + (ping ? masked_frame(0x89, "p") : masked_frame(0x88, "\x03\xe8")));
        receiver.notify_transport_eof();
        if (ping) {
            expect_ping(receiver, "p");
            expect_transport_end(receiver, websocket_termination::eof);
            EXPECT_EQ(drain(receiver), "\x8a\x01p"sv);
        } else {
            expect_close(receiver, websocket_close_status::normal_closure);
            expect_transport_end(receiver, websocket_termination::peer_close);
            EXPECT_EQ(drain(receiver), "\x88\x02\x03\xe8"sv);
        }
    }
}

TEST(Ruvia, ws_small_message_limit_allows_interleaved_full_size_ping) {
    const std::string payload(125, 'p');
    for (const bool client_sends : {false, true}) {
        websocket_protocol sender({.role_ = client_sends ? websocket_protocol_role::client : websocket_protocol_role::server, .mask_key_generator_ = &zero_mask});
        websocket_protocol receiver({.receive_message_limit_ = protocol_byte_limit::limited(2), .role_ = client_sends ? websocket_protocol_role::server : websocket_protocol_role::client, .mask_key_generator_ = &zero_mask});
        send_relay(sender, receiver, websocket_opcode::text, "a", {.final_ = false});
        EXPECT_FALSE(receiver.next_event());
        send_relay(sender, receiver, websocket_opcode::ping, payload);
        expect_ping(receiver, payload);
        relay(receiver, sender);
        expect_pong(sender, payload);
        send_relay(sender, receiver, websocket_opcode::text, "b");
        expect_message(receiver, "ab");
    }
}

TEST(Ruvia, ws_limits_backpressure_and_input_compaction) {
    const auto over_16m = "\x82\xff\0\0\0\0\x01\0\0\x01\0\0\0\0"sv;
    websocket_protocol owned_16m;
    feed_ok(owned_16m, over_16m);
    expect_error(owned_16m, 1009);
    http_io_buffer borrowed_16m_in, prefilled;
    borrowed_16m_in.append(over_16m);
    websocket_protocol borrowed_16m(borrowed_16m_in);
    expect_error(borrowed_16m, 1009);

    for (const std::size_t rx_limit : {std::size_t{256}, std::size_t{2048}}) {
        websocket_protocol rx({.receive_message_limit_ = protocol_byte_limit::limited(rx_limit), .send_message_limit_ = protocol_byte_limit::limited(1024)});
        send_ok(rx, websocket_opcode::binary, std::string(1024, 'r'), {.compress_ = false});
        (void)drain(rx);
        EXPECT_EQ(rx.submit_frame(websocket_opcode::binary, std::string(1025, 'r'), {.compress_ = false}), websocket_frame_submit_status::message_too_large);
        feed_ok(rx, std::string{'\x82', '\xfe', static_cast<char>((rx_limit + 1) >> 8), static_cast<char>((rx_limit + 1) & 0xff), '\0', '\0', '\0', '\0'});
        expect_error(rx, 1009);
    }
    for (const bool split : {false, true}) {
        websocket_protocol rx({.receive_message_limit_ = protocol_byte_limit::limited(4)});
        feed_ok(rx, "\002\203\0\0\0\0abc"sv);
        EXPECT_TRUE(!split || !rx.next_event());
        feed_ok(rx, "\200\202\0\0\0\0de"sv);
        expect_error(rx, 1009);
    }

    websocket_protocol s1({.send_message_limit_ = protocol_byte_limit::limited(1000), .compression_ = {.enabled_ = true}}), s2({.send_message_limit_ = protocol_byte_limit::limited(64), .compression_ = {.enabled_ = true}}), bounded({.max_buffered_input_bytes_ = ruvia::positive_size(32)});
    send_ok(s1, websocket_opcode::binary, std::string(600, 'a'), {.final_ = false, .compress_ = true});
    EXPECT_EQ(s1.submit_frame(websocket_opcode::binary, std::string(500, 'a'), {.final_ = true, .compress_ = true}), websocket_frame_submit_status::message_too_large);
    const auto inc = window_probe_prefix(64);
    send_ok(s2, websocket_opcode::binary, std::string_view(inc).substr(0, 32), {.final_ = false, .compress_ = true});
    send_ok(s2, websocket_opcode::binary, std::string_view(inc).substr(32, 32), {.final_ = true, .compress_ = true});

    const std::string ping("\x89\x81\0\0\0\0p", 7), bin = std::string("\x82\x94\0\0\0\0", 6) + std::string(20, 'b');
    feed_ok(bounded, ping + bin.substr(0, 10));
    expect_ping(bounded, "p");
    (void)drain(bounded);
    EXPECT_FALSE(bounded.next_event());
    feed_ok(bounded, std::string_view(bin).substr(10));
    expect_message(bounded, std::string(20, 'b'));
    prefilled.append("123456789");
    websocket_protocol full(prefilled, {.max_buffered_input_bytes_ = ruvia::positive_size(8)});
    EXPECT_TRUE(full.feed("x") == websocket_feed_status::backpressured && prefilled.size() == 9U);

    for (const auto [owned, following] : std::array{std::pair{true, false}, std::pair{true, true}, std::pair{false, false}, std::pair{false, true}}) {
        const std::string nested("\x82\x01x", 3), wire = std::string("\x82\x03", 2) + nested + (following ? std::string("\202\010abcdefgh", 10) : std::string{});
        mask_source masks;
        http_io_buffer ext_in;
        auto c = owned ? websocket_protocol({.role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &masks, .max_buffered_input_bytes_ = ruvia::positive_size(wire.size())}) : websocket_protocol(ext_in, {.role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &masks});
        owned ? feed_ok(c, wire) : ext_in.append(wire);
        const auto wrapper = c.next_event();
        ASSERT_TRUE(wrapper && wrapper->message() && wrapper->message()->text() == nested);
        owned ? feed_ok(c, wrapper->message()->text()) : ext_in.append(wrapper->message()->text());
        if (following) {
            expect_message(c, "abcdefgh");
        }
        expect_message(c, "x");
        EXPECT_TRUE(!c.next_event() && c.liveness_mode() == websocket_liveness_mode::open);
    }
}

TEST(Ruvia, ws_owned_input_rejects_frames_that_cannot_fit_after_backpressure) {
    // A complete frame must fit before the owned buffer can make progress.
    websocket_protocol receiver({.max_buffered_input_bytes_ = positive_size(8)});
    feed_ok(receiver, masked_frame(0x82, "ab"));
    expect_message(receiver, "ab", websocket_opcode::binary);
    feed_ok(receiver, "\x82\x83"sv);
    expect_error(receiver, 1009, websocket_termination::message_too_large);
    EXPECT_EQ(drain(receiver), "\x88\x02\x03\xf1"sv);

    // Even an incomplete header can rule out every legal frame that
    // would fit, without filling the buffer or receiving the masking key.
    for (const auto& [limit, prefix] : {std::pair{5U, "\x82"sv}, std::pair{2U, "\x82\xfe"sv}, std::pair{133U, "\x82\xfe"sv}, std::pair{263U, "\x82\xfe\x01"sv}}) {
        websocket_protocol short_header({.max_buffered_input_bytes_ = positive_size(limit)});
        feed_ok(short_header, prefix);
        expect_error(short_header, 1009, websocket_termination::message_too_large);
    }
    // FIN alone commits the next frame to all three remaining UTF-8 bytes.
    for (const auto capacity : {4U, 5U}) {
        websocket_protocol text({.role_ = websocket_protocol_role::client, .mask_key_generator_ = &zero_mask, .max_buffered_input_bytes_ = positive_size(capacity)});
        feed_ok(text, "\x01\x01\xf0"sv);
        ASSERT_FALSE(text.next_event());
        feed_ok(text, "\x80"sv);
        if (capacity == 4) {
            expect_error(text, 1009, websocket_termination::message_too_large);
        } else {
            ASSERT_FALSE(text.next_event());
            feed_ok(text, "\x03\x90\x80\x80"sv);
            expect_message(text, "\xf0\x90\x80\x80"sv);
        }
    }
    websocket_protocol exact({.max_buffered_input_bytes_ = positive_size(134)});
    const std::string payload(126, 'x');
    feed_ok(exact, "\x82\xfe"sv);
    ASSERT_FALSE(exact.next_event());
    feed_ok(exact, "\x00\x7e\0\0\0\0"sv);
    feed_ok(exact, payload);
    expect_message(exact, payload, websocket_opcode::binary);

    // A borrowed input can grow outside feed().
    http_io_buffer external;
    websocket_protocol borrowed(external, {.max_buffered_input_bytes_ = positive_size(8)});
    feed_ok(borrowed, "\x82\x83"sv);
    ASSERT_FALSE(borrowed.next_event());
    external.append("\0\0\0\0abc"sv);
    expect_message(borrowed, "abc", websocket_opcode::binary);
}

TEST(Ruvia, ws_client_masks_queued_slices_after_partial_writes) {
    const auto probe = window_probe_prefix(8192);
    for (const auto ack : {16U, 6144U}) {
        peer_pair peers;
        send_ok(peers.cli_, websocket_opcode::binary, probe);
        feed_ok(peers.srv_, peers.cli_.output_plan().frame_text().substr(0, ack));
        ASSERT_EQ(peers.cli_.consume_output(ack), websocket_output_consume_status::pending);
        const auto slice = peers.cli_.output_plan().frame_text().substr(9);
        const std::string expected(slice);
        send_relay(peers.cli_, peers.srv_, websocket_opcode::binary, slice);
        expect_message(peers.srv_, probe, websocket_opcode::binary);
        expect_message(peers.srv_, expected, websocket_opcode::binary);
    }
}

TEST(Ruvia, ws_borrowed_event_payload_survives_the_next_receive) {
    const std::string first(64, 'a'), second(64, 'b');
    for (const bool compressed : {false, true}) {
        for (const bool fragmented : {false, true}) {
            peer_pair peers({.enabled_ = compressed});
            if (fragmented) {
                send_relay(peers.cli_, peers.srv_, websocket_opcode::binary, std::string_view(first).substr(0, 32), {.final_ = false});
                ASSERT_FALSE(peers.srv_.next_event());
            }
            send_relay(peers.cli_, peers.srv_, websocket_opcode::binary, std::string_view(first).substr(fragmented ? 32 : 0));
            const auto event = peers.srv_.next_event();
            ASSERT_TRUE(event && event->message());
            ASSERT_EQ(peers.srv_.submit_borrowed_frame(websocket_opcode::binary, event->message()->text().substr(1), {.compress_ = false}), websocket_frame_submit_status::accepted);
            ASSERT_TRUE(peers.srv_.output_plan().borrowed_payload_text().empty());
            send_relay(peers.cli_, peers.srv_, websocket_opcode::binary, second);
            expect_message(peers.srv_, second, websocket_opcode::binary);
            relay(peers.srv_, peers.cli_);
            expect_message(peers.cli_, std::string_view(first).substr(1), websocket_opcode::binary);
        }
    }
}

TEST(Ruvia, ws_destruction_releases_pending_fragment_budget) {
    receive_budget budget{.limit_ = 1024};
    {
        websocket_protocol receiver({.receive_storage_ = budget.view()});
        feed_ok(receiver, masked_frame(0x02, std::string(64, 'x')));
        ASSERT_FALSE(receiver.next_event());
        ASSERT_GE(budget.held_, 64U);
    }
    EXPECT_EQ(budget.held_, 0U);
}

TEST(Ruvia, ws_borrowed_output_slicing_and_partial_writes) {
    const auto probe = window_probe_prefix(512);
    for (const auto ack : {16U, 384U}) {
        websocket_protocol sender;
        send_ok(sender, websocket_opcode::binary, probe);
        ASSERT_EQ(sender.consume_output(ack), websocket_output_consume_status::pending);
        const auto queued = sender.output_plan().frame_text(), slice = queued.substr(9, 64);
        const std::string expected = std::string(queued) + "\x82\x40" + std::string(slice);
        ASSERT_EQ(sender.submit_borrowed_frame(websocket_opcode::binary, slice), websocket_frame_submit_status::accepted);
        EXPECT_TRUE(sender.output_plan().borrowed_payload_text().empty() && sender.output_plan().frame_text() == expected);
    }

    for (const auto slice : {std::string_view(probe).substr(100, 64), std::string_view(probe).substr(80, 64)}) {
        websocket_protocol sender;
        ASSERT_EQ(sender.submit_borrowed_frame(websocket_opcode::binary, probe), websocket_frame_submit_status::accepted);
        ASSERT_EQ(sender.consume_output(104), websocket_output_consume_status::pending);
        ASSERT_EQ(sender.submit_borrowed_frame(websocket_opcode::binary, slice), websocket_frame_submit_status::accepted);
        ASSERT_EQ(sender.consume_output(probe.size() - 100), websocket_output_consume_status::pending);
        EXPECT_TRUE(sender.output_plan().borrowed_payload_text().empty());
        EXPECT_EQ(sender.output_plan().frame_text(), "\x82\x40" + std::string(slice));
    }
    http_io_buffer input, peer_in;
    websocket_protocol proto(input, {.receive_message_limit_ = protocol_byte_limit::unlimited(), .send_message_limit_ = protocol_byte_limit::unlimited()});
    const std::string payload(300, 'b');
    ASSERT_EQ(proto.submit_borrowed_frame(websocket_opcode::binary, payload), websocket_frame_submit_status::accepted);
    auto plan = proto.output_plan();
    EXPECT_TRUE(plan.frame_text().size() == 4U && plan.borrowed_payload_text().data() == payload.data() && plan.size() == 304U && proto.consume_output(104) == websocket_output_consume_status::pending);
    plan = proto.output_plan();
    EXPECT_TRUE(plan.frame_text().empty() && plan.borrowed_payload_text().data() == payload.data() + 100 && plan.borrowed_payload_text().size() == 200U && proto.consume_output(201) == websocket_output_consume_status::out_of_range && proto.consume_output(200) == websocket_output_consume_status::drained && proto.output_plan().size() == 0U);

    std::string msg("hello");
    ASSERT_EQ(proto.submit_borrowed_frame(websocket_opcode::text, msg), websocket_frame_submit_status::accepted);
    mask_source masks;
    auto peer = client(peer_in, masks);
    input.append(send_drain(peer, websocket_opcode::ping, "p"));
    expect_ping(proto, "p");
    msg[0] = 'X';
    EXPECT_TRUE(proto.output_plan().borrowed_payload_text().empty());
    peer_in.append(drain(proto));
    expect_message(peer, "hello");
    expect_pong(peer, "p");
}

TEST(Ruvia, ws_deflate_validates_padding_only_after_final_blocks) {
    // RFC 7692 §7.2.3.4: "Hello" ends two bits into the seventh octet.
    // Its six padding bits must be zero. In contrast the five ignored bits
    // inside the next stored-block header may be set (RFC 1951 §3.2.4).
    constexpr auto hello = "\xf3\x48\xcd\xc9\xc9\x07"sv;
    std::unique_ptr<websocket_deflate_decoder> shared_decoder;
    const websocket_deflate_codec_provider provider{
        .acquire_decoder_ = [](void* ctx) noexcept {
        return std::move(*static_cast<std::unique_ptr<websocket_deflate_decoder>*>(ctx));
    },
        .release_decoder_ = [](void* ctx, std::unique_ptr<websocket_deflate_decoder> dec) noexcept {
        auto& slot = *static_cast<std::unique_ptr<websocket_deflate_decoder>*>(ctx);
        if (!slot) {
            slot = std::move(dec);
        }
    },
        .context_ = &shared_decoder,
    };
    for (const bool shared : {false, true}) {
        websocket_protocol receiver({.compression_ = {.enabled_ = true, .client_no_context_takeover_ = shared}, .shared_deflate_ = shared ? provider : websocket_deflate_codec_provider{}});
        feed_ok(receiver, masked_frame(0x41, hello) + masked_frame(0x89, "ping") + masked_frame(0x80, "\x00\xf8"sv));
        expect_ping(receiver, "ping");
        EXPECT_EQ(drain(receiver), "\x8a\x04ping"sv);
        expect_message(receiver, "Hello", websocket_opcode::text);
        if (!shared) {
            feed_ok(receiver, masked_frame(0xc1, "\xf2\x00\x11\x00\x00"sv));
            expect_message(receiver, "Hello", websocket_opcode::text);
        }
        feed_ok(receiver, masked_frame(0x41, hello) + masked_frame(0x80, "\x04\x00"sv));
        expect_error(receiver, 1002, websocket_termination::protocol_error);
        EXPECT_EQ(drain(receiver), "\x88\x02\x03\xea"sv);
    }
}

TEST(Ruvia, ws_receive_storage_budget_and_deflate_windows) {
    for (const int win : {8, 15}) {
        auto msg = window_probe_prefix(win == 8 ? 8192 : 24576);
        msg.append(msg, msg.size() - (win == 8 ? 240 : 20000), 240);
        z_stream s{};
        ASSERT_EQ(deflateInit2(&s, 6, Z_DEFLATED, -(std::max)(win, 9), 8, Z_DEFAULT_STRATEGY), Z_OK);
        std::string comp(msg.size() + 256, '\0');
        s.next_in = reinterpret_cast<Bytef*>(msg.data());
        s.avail_in = static_cast<uInt>(msg.size());
        s.next_out = reinterpret_cast<Bytef*>(comp.data());
        s.avail_out = static_cast<uInt>(comp.size());
        const auto st = deflate(&s, Z_SYNC_FLUSH);
        const auto n = comp.size() - s.avail_out;
        deflateEnd(&s);
        ASSERT_TRUE(st == Z_OK && n >= 4U && n < msg.size() - 120);
        comp.resize(n - 4);
        for (const bool no_takeover : {false, true}) {
            client_endpoint peer({.enabled_ = true, .server_no_context_takeover_ = no_takeover, .server_max_window_bits_ = win});
            websocket_frame_header_bytes hdr;
            peer.input_.append(as_chars(std::span(hdr).first(encode_websocket_frame_header(hdr, static_cast<std::uint8_t>(websocket_opcode::binary), comp.size(), {.final_ = true, .rsv1_ = true}))));
            peer.input_.append(comp);
            expect_message(peer.protocol_, msg);
        }
    }

    // Zero extra receive budget reassembles buffered fragments in-place and accepts aliased re-feed.
    peer_pair zp, bp;
    const auto content = window_probe_prefix(2048);
    const auto nested = send_drain(zp.cli_, websocket_opcode::binary, content);
    const std::string_view nb(nested);
    send_ok(zp.cli_, websocket_opcode::binary, nb.substr(0, 64), {.final_ = false});
    send_ok(zp.cli_, websocket_opcode::binary, nb.substr(64, 512), {.final_ = false});
    send_ok(zp.cli_, websocket_opcode::binary, nb.substr(576));
    send_ok(zp.cli_, websocket_opcode::text, "tail");
    const auto z_wire = drain(zp.cli_);
    receive_budget zero_b{.limit_ = 0}, rb{.limit_ = 100000}, sb{.limit_ = 1024};
    websocket_protocol z_rx({.max_buffered_input_bytes_ = ruvia::positive_size(z_wire.size()), .receive_storage_ = zero_b.view()});
    feed_ok(z_rx, z_wire);
    const auto wrap = z_rx.next_event();
    ASSERT_TRUE(wrap && wrap->message() && wrap->message()->text() == nested);
    feed_ok(z_rx, wrap->message()->text());
    expect_message(z_rx, "tail");
    expect_message(z_rx, content);
    EXPECT_EQ(z_rx.bytes_received(), z_wire.size() + nested.size());

    // Fragment prefix survives partial continuation / control event and input buffer reallocation.
    const std::string prefix(18000, 'a'), suffix(300, 'b'), frag(30000, 'f');
    for (const bool with_ping : {false, true}) {
        websocket_protocol sender;
        send_ok(sender, websocket_opcode::binary, prefix, {.final_ = false});
        if (with_ping) {
            send_ok(sender, websocket_opcode::ping, "tick");
        }
        send_ok(sender, websocket_opcode::binary, suffix);
        const auto w = drain(sender);
        const auto split = w.size() - 100;
        http_io_buffer input;
        receive_budget b{.limit_ = 128 * 1024};
        websocket_protocol rx(input, {.role_ = websocket_protocol_role::client, .mask_key_generator_ = &zero_mask, .receive_storage_ = b.view()});
        input.append(std::string_view(w).substr(0, split));
        if (with_ping) {
            expect_ping(rx, "tick");
        } else {
            EXPECT_TRUE(!rx.next_event() && rx.needed_input_bytes() == 100U);
        }
        EXPECT_TRUE(rx.message_pending() && b.held_ >= prefix.size());
        input.reserve(input.capacity() + 1);
        input.append(std::string_view(w).substr(split));
        expect_message(rx, prefix + suffix);
        EXPECT_TRUE(!rx.message_pending() && !rx.next_event() && b.held_ == 0U);
    }

    // Reassembly budget bounds growth and settles to 0 on message_limit failure.
    websocket_protocol r_rx({.receive_storage_ = rb.view()}), s_rx({.receive_message_limit_ = protocol_byte_limit::limited(128), .receive_storage_ = sb.view()});
    EXPECT_FALSE(r_rx.message_pending());
    const auto first = send_drain(bp.cli_, websocket_opcode::binary, frag, {.final_ = false});
    feed_ok(r_rx, std::string_view(first).substr(0, 10));
    EXPECT_TRUE(!r_rx.next_event() && r_rx.message_pending());
    feed_ok(r_rx, std::string_view(first).substr(10));
    EXPECT_TRUE(!r_rx.next_event() && r_rx.message_pending() && rb.held_ >= frag.size());
    send_relay(bp.cli_, r_rx, websocket_opcode::binary, frag);
    expect_message(r_rx, frag + frag);
    EXPECT_TRUE(!r_rx.message_pending() && !r_rx.next_event() && rb.held_ == 0U);
    for (int i = 0; i < 2; ++i) {
        send_relay(bp.cli_, r_rx, websocket_opcode::binary, frag, {.final_ = false});
        EXPECT_FALSE(r_rx.next_event());
    }
    send_relay(bp.cli_, r_rx, websocket_opcode::binary, frag, {.final_ = false});
    expect_error(r_rx, 1009, websocket_termination::message_too_large);
    EXPECT_LE(rb.held_, rb.limit_);

    feed_ok(s_rx, masked_frame(0x01U, std::string(60, 'a')) + masked_frame(0x00U, std::string(40, 'b')));
    EXPECT_TRUE(!s_rx.next_event() && sb.held_ > 0U);
    feed_ok(s_rx, masked_frame(0x80U, std::string(50, 'c')));
    expect_error(s_rx, 1009);
    EXPECT_EQ(sb.held_, 0U);

    // Inflated message budget (private & shared decoder), aliased deflate, and BFINAL=1 frames.
    std::unique_ptr<websocket_deflate_decoder> shared_decoder;
    const websocket_deflate_codec_provider provider{
        .acquire_decoder_ = [](void* ctx) noexcept {
        return std::move(*static_cast<std::unique_ptr<websocket_deflate_decoder>*>(ctx));
    },
        .release_decoder_ = [](void* ctx, std::unique_ptr<websocket_deflate_decoder> dec) noexcept {
        auto& slot = *static_cast<std::unique_ptr<websocket_deflate_decoder>*>(ctx);
        if (!slot) {
            slot = std::move(dec);
        }
    },
        .context_ = &shared_decoder,
    };
    const std::string small(20000, 'z'), large(200000, 'z'), stored(20 * 1024, 'z');
    for (const bool shared : {false, true}) {
        const websocket_compression comp{.enabled_ = true, .client_no_context_takeover_ = shared};
        peer_pair p(comp);
        receive_budget b{.limit_ = 64 * 1024};
        websocket_protocol rx({.compression_ = comp, .shared_deflate_ = shared ? provider : websocket_deflate_codec_provider{}, .receive_storage_ = b.view()});
        send_relay(p.cli_, rx, websocket_opcode::text, small);
        expect_message(rx, small);
        EXPECT_GE(b.held_, small.size());
        send_relay(p.cli_, rx, websocket_opcode::text, large);
        expect_error(rx, 1009, websocket_termination::message_too_large);
        EXPECT_LE(b.held_, b.limit_);
    }
    constexpr auto next = "next compressed message"sv;
    std::string comp_out, dec_out;
    websocket_deflate_encoder encoder({.compression_level_ = 6, .window_bits_ = 15});
    websocket_deflate_decoder decoder(15);
    ASSERT_TRUE(encoder.deflate_message(next, comp_out));
    EXPECT_TRUE(decoder.inflate_message(comp_out, dec_out, protocol_byte_limit::limited(next.size())) == websocket_inflate_status::ok && dec_out == next);
    websocket_deflate_encoder stored_encoder({.compression_level_ = 0, .window_bits_ = 15});
    std::string aliased = stored, decoded;
    ASSERT_TRUE(stored_encoder.deflate_message(std::string_view(aliased), aliased) && std::string_view(aliased).substr(0, stored.size()) == stored);
    ASSERT_TRUE(decoder.inflate_message(std::string_view(aliased).substr(stored.size()), decoded, protocol_byte_limit::limited(stored.size())) == websocket_inflate_status::ok && decoded == stored);

    websocket_protocol bfinal_srv({.compression_ = {.enabled_ = true}});
    feed_ok(bfinal_srv, "\xC1\x81\0\0\0\0\x01"sv);
    expect_message(bfinal_srv, "");
    feed_ok(bfinal_srv, "\xC1\x87\0\0\0\0\xF2\x48\xCD\xC9\xC9\x07\x04"sv);
    expect_message(bfinal_srv, "Hello");
}
