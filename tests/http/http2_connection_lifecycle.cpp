#if defined(RUVIA_ENABLE_HTTP2)

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "http2_fixture.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_codec_memory.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "support/http2_hpack_fixture.h"

namespace {

using namespace ruvia::test::http2;

void append_open_get_request(std::string& wire, std::uint32_t stream_id) {
    append_frame(wire, ruvia::http2_frame_type::headers, flag_end_headers, stream_id, request_block("GET", "/"));
}

[[nodiscard]] ruvia::http2_feed_status feed_drained(ruvia::http2_connection& conn, std::string_view wire, std::string& output) {
    const auto res = conn.feed(wire);
    drain_events(conn);
    ruvia::test::drain_output(conn, output);
    return res;
}

}  // namespace

// RFC 9113 §6.8: terminate() sends GOAWAY with error code & last processed stream, then refuses input.
TEST(Ruvia, http2_public_terminate_sends_goaway_with_error_code) {
    {
        auto server = started_server();
        std::string wire;
        append_open_get_request(wire, 1);
        append_open_get_request(wire, 3);
        ASSERT_EQ(server.feed(wire), ruvia::http2_feed_status::accepted);
        drain_events(server);

        server.terminate(ruvia::http2_error_code::enhance_your_calm);
        const auto goaways = goaway_frames(ruvia::test::drain_output(server));
        ASSERT_EQ(goaways.size(), 1U);
        EXPECT_EQ(goaways[0].last_stream_id_, 3U);
        EXPECT_EQ(goaways[0].error_code_, static_cast<std::uint32_t>(ruvia::http2_error_code::enhance_your_calm));
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::enhance_your_calm);

        server.terminate(ruvia::http2_error_code::protocol_error);
        EXPECT_TRUE(goaway_frames(ruvia::test::drain_output(server)).empty());
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::enhance_your_calm);
        wire.clear();
        append_open_get_request(wire, 5);
        EXPECT_EQ(server.feed(wire), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.submit_ping(), ruvia::http_submit_status::closed);
    }
    {
        auto client = client_without_preface();
        ASSERT_EQ(client.begin_drain(), ruvia::http_submit_status::accepted);
        (void)ruvia::test::drain_output(client);
        client.terminate(ruvia::http2_error_code::no_error);
        const auto goaways = goaway_frames(ruvia::test::drain_output(client));
        ASSERT_EQ(goaways.size(), 1U);
        EXPECT_TRUE(goaways[0].last_stream_id_ == 0U && goaways[0].error_code_ == 0U);
        EXPECT_EQ(client.connection_error(), ruvia::http2_error_code::no_error);
        EXPECT_FALSE(client.submit_request_head({.authority_ = "example.test"}).has_value());
    }
}

TEST(Ruvia, http2_unknown_reset_and_goaway_codes_are_not_http3_errors) {
    // 0x010c is REQUEST_CANCELLED in HTTP/3, but undefined in HTTP/2.
    constexpr auto wire = static_cast<ruvia::http2_error_code>(0x010c);
    auto client = prepared_client();
    auto [status, log] = feed_and_log(client, settings_frame() + rst_stream_frame(1, wire) + goaway_frame_wire(1, wire));
    ASSERT_EQ(status, ruvia::http2_feed_status::accepted);
    ASSERT_EQ(log.sequence_, "CG");
    EXPECT_EQ(log.closes_[0].received_error(), wire);
    EXPECT_EQ(log.closes_[0].error(), ruvia::http2_error_code::internal_error);
    EXPECT_EQ(log.goaways_[0].received_error(), wire);
    EXPECT_EQ(log.goaways_[0].error(), ruvia::http2_error_code::internal_error);
}

TEST(Ruvia, http2_public_peer_induced_stream_errors_end_in_enhance_your_calm) {
    const auto trailer = encode_headers({{"x-trailer", "1"}});
    for (const bool drain_each : {true, false}) {
        auto server = started_server();
        const std::size_t limit = drain_each ? 1024 : 1000;
        for (std::size_t round = 0; round <= limit; ++round) {
            const auto sid = static_cast<std::uint32_t>(round * 2 + 1);
            std::string wire;
            append_open_get_request(wire, sid);
            append_frame(wire, ruvia::http2_frame_type::headers, flag_end_headers, sid, trailer);
            const auto res = server.feed(wire);
            drain_events(server);
            if (round < limit) {
                ASSERT_EQ(res, ruvia::http2_feed_status::accepted);
                EXPECT_FALSE(server.connection_error());
            } else {
                EXPECT_EQ(res, ruvia::http2_feed_status::protocol_failure);
                EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::enhance_your_calm);
            }
            if (drain_each) {
                (void)ruvia::test::drain_output(server);
            }
        }
    }
}

TEST(Ruvia, http2_public_owner_resets_and_drained_pings_do_not_consume_peer_error_budgets) {
    auto server = started_server();
    for (std::size_t round = 0; round != 1100; ++round) {
        const auto sid = static_cast<std::uint32_t>(round * 2 + 1);
        std::string wire;
        append_open_get_request(wire, sid);
        wire += ping_frame("keepaliv");
        ASSERT_EQ(server.feed(wire), ruvia::http2_feed_status::accepted);
        ASSERT_TRUE(take_request_head(server).has_value());
        ASSERT_EQ(server.submit_reset(sid, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        drain_events(server);
        (void)ruvia::test::drain_output(server);
    }
    EXPECT_FALSE(server.connection_error());
}

TEST(Ruvia, http2_public_submit_ping_keeps_one_liveness_probe_outstanding) {
    auto server = started_server();
    ASSERT_EQ(server.submit_ping(), ruvia::http_submit_status::accepted);
    const auto probe = ruvia::test::drain_output(server);
    EXPECT_EQ(probe.size(), ruvia::http2_frame_header_bytes + 8);
    const auto payload = ping_payload(probe);
    ASSERT_EQ(payload.size(), 8U);

    EXPECT_EQ(server.submit_ping(), ruvia::http_submit_status::accepted);
    EXPECT_FALSE(server.wants_write());

    const auto ack = ping_frame(payload, /*ack=*/true);
    ASSERT_EQ(server.feed(ack), ruvia::http2_feed_status::accepted);
    EXPECT_FALSE(server.next_event() || server.draining());
    ASSERT_EQ(server.submit_ping(), ruvia::http_submit_status::accepted);
    EXPECT_EQ(ruvia::test::drain_output(server), probe);

    ASSERT_EQ(server.begin_drain(), ruvia::http_submit_status::accepted);
    const auto drain_out = ruvia::test::drain_output(server);
    const auto drain_ping = ping_payload(drain_out);
    EXPECT_EQ(drain_ping.size(), 8U);
    EXPECT_NE(drain_ping, payload);

    const auto invalid = make_frame(ruvia::http2_frame_type::ping, 0, 1, "12345678");
    EXPECT_EQ(server.feed(invalid), ruvia::http2_feed_status::protocol_failure);
    EXPECT_TRUE(server.local_draining() && !server.peer_draining() && !server.drain_final());
    EXPECT_EQ(server.submit_ping(), ruvia::http_submit_status::closed);
}

TEST(Ruvia, http2_public_non_progress_frame_floods_end_in_enhance_your_calm) {
    const std::array frames{
        make_frame(ruvia::http2_frame_type::data, 0, 1),
        window_update_frame(0, 1),
        ping_frame("keepaliv"),
        ping_frame("notoursx", /*ack=*/true),
        settings_frame(),
        make_frame(ruvia::http2_frame_type::priority, 0, 1, std::string_view("\0\0\0\0\x0f", 5)),
        make_frame(ruvia::http2_frame_type::priority_update, 0, 0, std::string_view("\0\0\0\x01u=2", 7)),
        make_frame(static_cast<ruvia::http2_frame_type>(0xfa), 0, 0, "grease"),
    };
    for (std::size_t i = 0; i < frames.size(); ++i) {
        SCOPED_TRACE(i);
        auto server = started_server();
        std::string req;
        append_open_get_request(req, 1);
        ASSERT_EQ(server.feed(req), ruvia::http2_feed_status::accepted);
        ASSERT_TRUE(take_request_head(server).has_value());
        std::string out;
        ruvia::test::drain_output(server, out);
        for (std::size_t count = 0; count != 1000; ++count) {
            ASSERT_EQ(feed_drained(server, frames[i], out), ruvia::http2_feed_status::accepted);
        }
        EXPECT_FALSE(server.connection_error());
        out.clear();
        EXPECT_EQ(feed_drained(server, frames[i], out), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::enhance_your_calm);
        const auto goaways = goaway_frames(out);
        ASSERT_EQ(goaways.size(), 1U);
        EXPECT_EQ(goaways[0].error_code_, static_cast<std::uint32_t>(ruvia::http2_error_code::enhance_your_calm));
    }
}

TEST(Ruvia, http2_public_stream_progress_refunds_non_progress_budget_and_ping_acks_are_free) {
    auto server = started_server({.settings_ = {.max_non_progress_frames_ = 20}});
    EXPECT_EQ(server.received_stream_progress(), 0U);
    std::string out;
    const auto block = request_block("GET", "/");
    for (std::size_t round = 0; round != 200; ++round) {
        const auto sid = static_cast<std::uint32_t>(round * 2 + 1);
        auto wire = make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, sid, block);
        for (int p = 0; p != 10; ++p) {
            wire += ping_frame("keepaliv");
        }
        wire += window_update_frame(0, 1);
        const auto before = server.received_stream_progress();
        ASSERT_EQ(server.feed(wire), ruvia::http2_feed_status::accepted);
        EXPECT_GT(server.received_stream_progress(), before);
        ASSERT_TRUE(take_request_head(server).has_value());
        ruvia::http_response resp;
        resp.static_body(ruvia::static_text{"ok"});
        ASSERT_EQ(submit_buffered_response(server, sid, resp), ruvia::http_submit_status::accepted);
        ruvia::test::drain_output(server, out);
    }
    const auto progress = server.received_stream_progress();
    const auto ping = ping_frame("keepaliv");
    for (int i = 0; i != 20; ++i) {
        ASSERT_EQ(feed_drained(server, ping, out), ruvia::http2_feed_status::accepted);
    }
    EXPECT_EQ(server.received_stream_progress(), progress);
    EXPECT_EQ(feed_drained(server, ping, out), ruvia::http2_feed_status::protocol_failure);
    EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::enhance_your_calm);

    // Own PING ACKs are free even with max_non_progress_frames_ == 1; 0 is invalid.
    auto strict = started_server({.settings_ = {.max_non_progress_frames_ = 1}});
    for (int i = 0; i != 5; ++i) {
        ASSERT_EQ(strict.submit_ping(), ruvia::http_submit_status::accepted);
        const auto probe = ruvia::test::drain_output(strict);
        const auto ack = ping_frame(ping_payload(probe), /*ack=*/true);
        ASSERT_EQ(feed_drained(strict, ack, out), ruvia::http2_feed_status::accepted);
    }
    EXPECT_FALSE(strict.connection_error());
    EXPECT_THROW((void)ruvia::http2_connection::server({.settings_ = {.max_non_progress_frames_ = 0}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http2_connection::client({.settings_ = {.max_non_progress_frames_ = 0}}), std::invalid_argument);
}

TEST(Ruvia, http2_public_malformed_stream_reset_budgets_for_server_and_client) {
    // Server bounds malformed request resets at 32 even with interleaved valid requests.
    auto server = started_server();
    const auto malformed = encode_headers({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}});
    std::uint32_t sid = 1;
    for (std::uint32_t i = 0; i != 32; ++i) {
        const auto f = make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, sid, malformed);
        sid += 2;
        const auto res = server.feed(f);
        drain_events(server);
        (void)ruvia::test::drain_output(server);
        EXPECT_EQ(res, i + 1 == 32 ? ruvia::http2_feed_status::protocol_failure : ruvia::http2_feed_status::accepted);
        if (i + 1 == 32) {
            EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::enhance_your_calm);
        } else if (i == 15) {
            const auto valid_id = sid;
            sid += 2;
            const auto vf = make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, valid_id, request_block("GET", "/"));
            ASSERT_EQ(server.feed(vf), ruvia::http2_feed_status::accepted);
            ASSERT_TRUE(take_request_head(server).has_value());
            ruvia::http_response resp;
            resp.status(ruvia::http_status::no_content);
            ASSERT_EQ(submit_buffered_response(server, valid_id, resp), ruvia::http_submit_status::accepted);
            (void)ruvia::test::drain_output(server);
        }
    }

    // Client malformed response resets do not consume server abuse budget.
    auto client = ruvia::http2_connection::client({});
    const auto s = settings_frame();
    ASSERT_EQ(client.feed(s), ruvia::http2_feed_status::accepted);
    std::array<ruvia::http_stream_id, 32> ids{};
    for (auto& id : ids) {
        const auto sub = client.submit_request_head({.authority_ = "example.test"});
        ASSERT_TRUE(sub.has_value());
        id = *sub;
    }
    (void)ruvia::test::drain_output(client);
    const auto bad_resp = encode_headers({{"content-type", "text/plain"}});
    for (const auto id : ids) {
        const auto f = make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, id, bad_resp);
        ASSERT_EQ(client.feed(f), ruvia::http2_feed_status::accepted);
        drain_events(client);
        (void)ruvia::test::drain_output(client);
        EXPECT_FALSE(client.connection_error());
    }
}

TEST(Ruvia, http2_rapid_reset_cannot_bank_unlimited_credits_from_completed_responses) {
    http2_pair peers;
    for (int i = 0; i < 10; ++i) {
        const auto id = peers.send_request({.authority_ = "example.test", .target_ = "/ok"});
        drain_events(peers.server_);
        ASSERT_TRUE(peers.server_.submit_streaming_response_head(id, ruvia::http_response{}).has_value());
        ASSERT_EQ(peers.server_.submit_data(id, "ok", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
        peers.to_client();
        drain_events(peers.client_);
    }

    bool tripped = false;
    for (std::uint32_t i = 0; i <= ruvia::max_unprocessed_stream_resets; ++i) {
        const auto id = peers.client_.submit_request_head({.authority_ = "example.test", .target_ = "/rst"});
        ASSERT_TRUE(id.has_value());
        ASSERT_EQ(peers.client_.submit_reset(*id, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        const auto status = peers.feed_to_server();
        drain_events(peers.server_);
        if (status != ruvia::http2_feed_status::accepted) {
            EXPECT_EQ(i, ruvia::max_unprocessed_stream_resets);
            EXPECT_EQ(peers.server_.connection_error(), ruvia::http2_error_code::enhance_your_calm);
            tripped = true;
            break;
        }
    }
    EXPECT_TRUE(tripped);
}

TEST(Ruvia, http2_public_submission_stops_after_failure_but_continues_during_drain) {
    const auto bad_ping = make_frame(ruvia::http2_frame_type::ping, 0, 0);
    // 1. Client data submission stops after fatal connection error.
    for (const bool blocked : {false, true}) {
        for (const auto fin : {ruvia::http_stream_end::keep_open, ruvia::http_stream_end::end_stream}) {
            auto client = ruvia::http2_connection::client({});
            const auto s = blocked ? settings_frame(setting_payload(ruvia::http2_setting_id::initial_window_size, 0)) : settings_frame();
            ASSERT_EQ(client.feed(s), ruvia::http2_feed_status::accepted);
            const auto id = client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()});
            ASSERT_TRUE(id.has_value());
            (void)ruvia::test::drain_output(client);
            ASSERT_EQ(client.feed(bad_ping), ruvia::http2_feed_status::protocol_failure);
            EXPECT_EQ(client.connection_error(), ruvia::http2_error_code::frame_size_error);
            (void)ruvia::test::drain_output(client);
            EXPECT_EQ(client.submit_data(*id, fin == ruvia::http_stream_end::end_stream ? "" : "content", fin, 65535).status_, ruvia::http_data_submit_status::closed);
            EXPECT_EQ(client.finish_request(*id), ruvia::http_finish_status::closed);
            EXPECT_FALSE(client.wants_write());
        }
    }

    // 2. Existing stream continues sending during local or peer graceful drain.
    for (const bool peer_goaway : {false, true}) {
        auto client = ruvia::http2_connection::client({});
        const auto s = settings_frame();
        ASSERT_EQ(client.feed(s), ruvia::http2_feed_status::accepted);
        const auto id = client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()});
        ASSERT_TRUE(id.has_value());
        if (peer_goaway) {
            const auto g = goaway_frame_wire(1);
            ASSERT_EQ(client.feed(g), ruvia::http2_feed_status::accepted);
        } else {
            ASSERT_EQ(client.begin_drain(), ruvia::http_submit_status::accepted);
        }
        (void)ruvia::test::drain_output(client);
        EXPECT_EQ(client.submit_data(*id, "content", ruvia::http_stream_end::end_stream, 65535).status_, ruvia::http_data_submit_status::complete);
        EXPECT_EQ(client.pending_data_output_bytes(*id), 7U);
    }

    // 3. Server response submissions all report closed after fatal connection error.
    for (const bool body_open : {false, true}) {
        auto server = ruvia::http2_connection::server({});
        auto [st, log] = feed_and_log(server, server_request_wire({}));
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        if (body_open) {
            ASSERT_TRUE(server.submit_streaming_response_head(1, ruvia::http_response{}).has_value());
        }
        ruvia::http_response buf;
        buf.body("response");
        const std::array tf{ruvia::http_header_view{"x-final", "done"}};
        const auto trailers = ruvia::validate_http_response_trailers(tf);
        const auto built = log.requests_[0].build_request();
        const auto val = server.validate_websocket_handshake(1, built);
        (void)ruvia::test::drain_output(server);
        ASSERT_EQ(server.feed(bad_ping), ruvia::http2_feed_status::protocol_failure);
        (void)ruvia::test::drain_output(server);

        EXPECT_TRUE(rejected_with(server.submit_response_head(1, buf), ruvia::http_response_head_error::closed));
        EXPECT_TRUE(rejected_with(server.submit_streaming_response_head(1, ruvia::http_response{}), ruvia::http_response_head_error::closed));
        EXPECT_EQ(submit_buffered_response(server, 1, buf), ruvia::http_submit_status::closed);
        EXPECT_TRUE(rejected_with(server.submit_connect_response_head(1, buf), ruvia::http_response_head_error::closed));
        EXPECT_TRUE(rejected_with(server.submit_interim_response_head(1, ruvia::http_interim_response_head(ruvia::http_status::continue_)), ruvia::http_response_head_error::closed));
        EXPECT_EQ(server.finish_response(1, trailers), ruvia::http_finish_status::closed);
        EXPECT_TRUE(rejected_with(server.submit_websocket_handshake(1, built, val), ruvia::http_response_head_error::closed));
        EXPECT_FALSE(server.wants_write());
    }
}

TEST(Ruvia, http2_public_failed_connection_cleanup_and_tunnel_retirement) {
    const auto bad_ping = make_frame(ruvia::http2_frame_type::ping, 0, 0);
    // 1. Failed server releases request & held credit without emitting frames.
    {
        auto server = ruvia::http2_connection::server({});
        auto wire = opening_wire();
        append_frame(wire, ruvia::http2_frame_type::headers, flag_end_headers, 1, request_block("POST", "/upload"));
        const std::string chunk(16384, 'x');
        for (int i = 0; i < 32; ++i) {
            append_frame(wire, ruvia::http2_frame_type::data, 0, 1, chunk);
        }
        auto [st, log] = feed_and_log(server, wire, /*hold_credit=*/true);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        ASSERT_TRUE(log.held_credit_ && log.held_credit_->valid());
        (void)ruvia::test::drain_output(server);
        ASSERT_EQ(server.feed(bad_ping), ruvia::http2_feed_status::protocol_failure);
        (void)ruvia::test::drain_output(server);
        EXPECT_EQ(server.submit_reset(1, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        log.held_credit_.reset();
        EXPECT_TRUE(server.stream_aborted(1));
        EXPECT_FALSE(server.wants_write());
    }
    // 2. Failed client retires a peer-finished CONNECT tunnel with GOAWAY only.
    {
        auto client = ruvia::http2_connection::client({});
        const auto id = client.submit_request_head({.method_ = "CONNECT", .authority_ = "example.test:443"});
        ASSERT_TRUE(id.has_value());
        auto wire = settings_frame();
        append_frame(wire, ruvia::http2_frame_type::headers, flag_end_headers, *id, status_block("200"));
        append_frame(wire, ruvia::http2_frame_type::data, flag_end_stream, *id);
        auto [st, log] = feed_and_log(client, wire);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        EXPECT_EQ(log.sequence_, "HX");
        EXPECT_TRUE(client.send_window_state(*id).has_value());
        (void)ruvia::test::drain_output(client);
        ASSERT_EQ(client.feed(bad_ping), ruvia::http2_feed_status::protocol_failure);
        const auto frames = take_frames(client);
        ASSERT_EQ(frames.size(), 1U);
        EXPECT_TRUE(frames[0].is(ruvia::http2_frame_type::goaway));
        EXPECT_FALSE(client.send_window_state(*id));
        EXPECT_TRUE(client.stream_aborted(*id));
    }
}

TEST(Ruvia, http2_interim_headers_refund_non_progress_budget_without_ending_the_response) {
    auto client = client_without_preface({.settings_ = {.max_non_progress_frames_ = 1}});
    ASSERT_TRUE(client.submit_request_head({.authority_ = "example.test"}));
    auto wire = settings_frame() + ping_frame();
    append_header_section(wire, 1, status_block("103"), false, false);
    wire += ping_frame();
    append_response(wire, 1, "200", "done");

    auto [status, log] = feed_and_log(client, wire);
    ASSERT_EQ(status, ruvia::http2_feed_status::accepted);
    EXPECT_EQ(log.sequence_, "IHDE");
    EXPECT_EQ(log.text(1), "done");
}

TEST(Ruvia, http2_public_client_informational_response_contracts) {
    // 1. Long 103 sequence (300) precedes final 200.
    {
        auto client = prepared_client();
        auto wire = settings_frame();
        const auto hint = status_block("103", {{"link", "</asset>; rel=preload"}});
        for (int i = 0; i < 300; ++i) {
            append_header_section(wire, 1, hint, false, false);
        }
        append_response(wire, 1, "200", "final body");
        auto [st, log] = feed_and_log(client, wire);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        ASSERT_EQ(log.interims_.size(), 300U);
        EXPECT_EQ(log.interims_[0].head().status().value(), 103U);
        EXPECT_EQ(log.interims_[0].head().header("link"), "</asset>; rel=preload");
        EXPECT_EQ(log.text(1), "final body");
        EXPECT_EQ(log.ends_[0].semantics_, ruvia::http_message_content_semantics::content);
    }

    // 2. 103 metadata (Content-Length/Trailer/Date) does not frame or leak into final responses.
    for (const std::string_view length : {"0", "123"}) {
        auto client = prepared_client();
        ASSERT_EQ(require_http2(client.submit_request_head({.authority_ = "example.test"})), 3U);
        auto wire = settings_frame();
        append_header_section(wire, 1, status_block("103", {{"content-length", length}, {"trailer", "x-checksum"}, {"date", "Sun, 06 Nov 1994 08:49:37 GMT"}, {"date", "Mon, 07 Nov 1994 08:49:37 GMT"}}), false, true);
        append_response(wire, 1, "200", "abc");
        append_response(wire, 3, "200", "next");
        auto [st, log] = feed_and_log(client, wire);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        EXPECT_EQ(log.sequence_, "IHDEHDE");
        EXPECT_EQ(log.interims_[0].head().headers().size(), 4U);
        EXPECT_TRUE(log.responses_[0].head_.headers().empty());
        EXPECT_EQ(log.text(1), "abc");
        EXPECT_EQ(log.text(3), "next");
    }

    // 3. GOAWAY excluding a stream that already received 103 is a protocol error (must not replay).
    for (const std::size_t count : {std::size_t{1}, std::size_t{256}}) {
        auto client = prepared_client();
        auto wire = settings_frame();
        const auto hint = status_block("103");
        for (std::size_t i = 0; i < count; ++i) {
            append_header_section(wire, 1, hint, false, false);
        }
        auto [st, log] = feed_and_log(client, wire);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        ASSERT_EQ(log.interims_.size(), count);
        (void)ruvia::test::drain_output(client);
        const auto goaway = goaway_frame_wire(0);
        EXPECT_EQ(client.feed(goaway), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(client.connection_error(), ruvia::http2_error_code::protocol_error);
        EXPECT_FALSE(client.next_event());
        EXPECT_FALSE(goaway_frames(ruvia::test::drain_output(client)).empty());
    }

    // 4. Informational 100/103 with END_STREAM resets the stream.
    for (const std::string_view status : {"100", "103"}) {
        auto client = prepared_client();
        auto wire = settings_frame();
        append_header_section(wire, 1, status_block(status), true, false);
        auto [st, log] = feed_and_log(client, wire);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        ASSERT_EQ(log.sequence_, "C");
        EXPECT_EQ(log.closes_[0].source(), ruvia::http_stream_close_source::local);
        EXPECT_EQ(log.closes_[0].error(), ruvia::http2_error_code::protocol_error);
    }
}

TEST(Ruvia, http2_empty_data_requires_a_final_response_head) {
    for (const bool padded : {false, true}) {
        auto client = prepared_client();
        ASSERT_EQ(require_http2(client.submit_request_head({.authority_ = "example.test"})), 3U);
        auto wire = settings_frame();
        append_header_section(wire, 1, status_block("103"), false, false);
        append_frame(wire, ruvia::http2_frame_type::data, padded ? flag_padded : std::uint8_t{0}, 1, padded ? std::string_view("\x01\x00", 2) : std::string_view{});
        append_response(wire, 3, "200", "ok");
        auto [st, log] = feed_and_log(client, wire);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        ASSERT_EQ(log.closes_.size(), 1U);
        EXPECT_EQ(log.closes_[0].stream_id(), 1U);
        EXPECT_EQ(log.closes_[0].error(), ruvia::http2_error_code::protocol_error);
        EXPECT_FALSE(log.ended(1));
        EXPECT_TRUE(log.ended(3));
    }
}

TEST(Ruvia, http2_response_status_can_forbid_trailers_even_when_content_is_empty) {
    for (const std::string_view status : {"204", "304"}) {
        auto client = prepared_client();
        auto wire = settings_frame();
        append_response(wire, 1, status, {}, "etag", "\"v1\"");
        auto [st, log] = feed_and_log(client, wire);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        EXPECT_FALSE(log.ended(1));
        ASSERT_EQ(log.closes_.size(), 1U);
        EXPECT_EQ(log.closes_[0].error(), ruvia::http2_error_code::protocol_error);
    }
}

TEST(Ruvia, http2_public_response_ownership_trailers_statuses_and_semantics) {
    // 1. Owned head and trailers outlive replaced connection.
    {
        auto client = prepared_client();
        auto wire = settings_frame();
        append_frame(wire, ruvia::http2_frame_type::headers, flag_end_headers, 1, status_block("200", {{"x-test", "owned"}}));
        append_frame(wire, ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 1, encode_headers({{"x-trace", "done"}}));
        auto [st, log] = feed_and_log(client, wire);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        ASSERT_EQ(log.sequence_, "HE");
        client = ruvia::http2_connection::client({});
        EXPECT_EQ(log.responses_[0].head_.header("x-test"), "owned");
        EXPECT_EQ(log.ends_[0].trailers_.front().name(), "x-trace");
        EXPECT_EQ(log.ends_[0].trailers_.front().value(), "done");
    }

    // 2. RFC 9110 §6.5.1 / RFC 9113 §8.2.2: forbidden trailers discarded; connection-specific resets stream.
    for (const std::string_view name : {"content-type", "date", "connection"}) {
        const bool malformed = name == "connection";
        auto client = prepared_client();
        auto wire = settings_frame();
        append_response(wire, 1, "200", "abc", name, "text/plain");
        auto [st, log] = feed_and_log(client, wire);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        EXPECT_EQ(log.ends_.size(), malformed ? 0U : 1U);
        EXPECT_EQ(log.closes_.size(), malformed ? 1U : 0U);
        if (malformed) {
            EXPECT_EQ(log.closes_[0].error(), ruvia::http2_error_code::protocol_error);
        } else {
            EXPECT_TRUE(log.ends_[0].trailers_.empty());
        }
        EXPECT_FALSE(client.connection_error());
    }

    // 3. RFC 9110 §15: 000..099 and 600..999 map to 500 while preserving received_status().
    for (const auto& [status, val] : std::array{std::pair{"600", 600}, std::pair{"099", 99}, std::pair{"000", 0}}) {
        auto client = prepared_client();
        auto wire = settings_frame();
        append_response(wire, 1, status);
        auto [st, log] = feed_and_log(client, wire);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        ASSERT_EQ(log.responses_.size(), 1U);
        EXPECT_EQ(log.responses_[0].head_.status(), ruvia::http_status::internal_server_error);
        EXPECT_EQ(log.responses_[0].head_.received_status().value(), val);
    }

    // 4. HEAD 200 and GET 304 report metadata_only; GET 200 with body reports content.
    for (const auto& [method, code, body, sem] : std::array{
             std::tuple{"HEAD", "200", "", ruvia::http_message_content_semantics::metadata_only},
             std::tuple{"GET", "304", "", ruvia::http_message_content_semantics::metadata_only},
             std::tuple{"GET", "200", "body", ruvia::http_message_content_semantics::content},
         }) {
        auto client = prepared_client(method);
        auto wire = settings_frame();
        append_response(wire, 1, code, body);
        auto [st, log] = feed_and_log(client, wire);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        ASSERT_EQ(log.ends_.size(), 1U);
        EXPECT_TRUE(log.ends_[0].trailers_.empty());
        EXPECT_EQ(log.ends_[0].semantics_, sem);
    }
}

TEST(Ruvia, http2_public_single_and_fragmented_fields_are_owned_and_keep_hpack_indexes) {
    const std::string head_name = "x-field-" + std::string(48, 'h');
    const std::string trailer_name = "x-field-" + std::string(48, 't');
    const std::string head_val(256, 'h');
    const std::string trailer_val(256, 't');

    for (const bool is_server : {true, false}) {
        for (const bool fragmented : {false, true}) {
            auto conn = is_server ? ruvia::http2_connection::server({}) : prepared_client();
            if (!is_server) {
                ASSERT_TRUE(conn.submit_request_head({.authority_ = "example.test", .target_ = "/two"}).has_value());
            }
            auto head = is_server ? request_block("GET", "/owned") : status_block("200");
            const auto offset = head.size();
            ruvia::test::hpack_encoder::encode_header(head, head_name, head_val);
            head[offset] = static_cast<char>(0x40);  // Incremental indexing -> index 63 after trailer.
            std::string trailer;
            ruvia::test::hpack_encoder::encode_header(trailer, trailer_name, trailer_val);
            trailer[0] = static_cast<char>(0x40);  // Incremental indexing -> index 62.

            auto wire = is_server ? client_preface() : settings_frame();
            append_header_section(wire, 1, head, false, fragmented);
            append_header_section(wire, 1, trailer, true, fragmented);
            auto [s1, log1] = feed_and_log(conn, wire);
            wire.assign(wire.size(), '#');
            ASSERT_EQ(s1, ruvia::http2_feed_status::accepted);
            ASSERT_EQ(log1.ends_.size(), 1U);
            EXPECT_EQ(log1.ends_[0].trailers_.front().name(), trailer_name);
            EXPECT_EQ(log1.ends_[0].trailers_.front().value(), trailer_val);
            if (is_server) {
                EXPECT_EQ(request_header(log1.requests_[0], head_name), head_val);
            } else {
                EXPECT_EQ(log1.responses_[0].head_.header(head_name), head_val);
            }

            head.resize(offset);
            head.push_back(static_cast<char>(0xbf));     // Dynamic index 63.
            trailer.assign(1, static_cast<char>(0xbe));  // Dynamic index 62.
            wire.clear();
            append_header_section(wire, 3, head, false, fragmented);
            append_header_section(wire, 3, trailer, true, fragmented);
            auto [s2, log2] = feed_and_log(conn, wire);
            wire.assign(wire.size(), '#');
            ASSERT_EQ(s2, ruvia::http2_feed_status::accepted);
            ASSERT_EQ(log2.ends_.size(), 1U);
            EXPECT_EQ(log2.ends_[0].trailers_.front().value(), trailer_val);
            if (is_server) {
                EXPECT_EQ(request_header(log2.requests_[0], head_name), head_val);
            } else {
                EXPECT_EQ(log2.responses_[0].head_.header(head_name), head_val);
            }
        }
    }
}

TEST(Ruvia, http2_public_205_head_metadata_and_content_discard) {
    // 1. HEAD 205 keeps nonzero Content-Length as metadata_only.
    {
        auto client = prepared_client("HEAD");
        const auto wire = settings_frame() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 1, status_block("205", {{"content-length", "7"}}));
        auto [st, log] = feed_and_log(client, wire);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        ASSERT_EQ(log.sequence_, "HE");
        EXPECT_EQ(log.responses_[0].head_.status(), ruvia::http_status::reset_content);
        EXPECT_EQ(log.responses_[0].head_.header("content-length"), "7");
        EXPECT_EQ(log.ends_[0].semantics_, ruvia::http_message_content_semantics::metadata_only);
    }

    // 2. GET 205 discards content and automatically returns connection flow-control credit.
    const std::string bulk(16384, 'e');
    constexpr int bulk_frames = 33;
    for (const bool declared : {false, true}) {
        auto client = prepared_client();
        auto block = status_block("205");
        if (declared) {
            ruvia::test::hpack_encoder::encode_header(block, "content-length", std::to_string(bulk.size() * bulk_frames));
        }
        auto wire = settings_frame();
        append_frame(wire, ruvia::http2_frame_type::settings, flag_ack, 0);
        append_frame(wire, ruvia::http2_frame_type::headers, flag_end_headers, 1, block);
        for (int i = 0; i != bulk_frames; ++i) {
            append_frame(wire, ruvia::http2_frame_type::data, i + 1 == bulk_frames ? flag_end_stream : 0, 1, bulk);
        }
        auto [st, log] = feed_and_log(client, wire);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        EXPECT_EQ(log.sequence_, "HE");
        EXPECT_TRUE(has_frame(take_frames(client), ruvia::http2_frame_type::window_update, 0));
    }

    // 3. Content-Length mismatch on 205 still resets the stream (RFC 9113 §8.1.1).
    {
        auto client = prepared_client();
        auto wire = settings_frame();
        append_frame(wire, ruvia::http2_frame_type::headers, flag_end_headers, 1, status_block("205", {{"content-length", "2"}}));
        append_frame(wire, ruvia::http2_frame_type::data, flag_end_stream, 1, "hello");
        auto [st, log] = feed_and_log(client, wire);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        EXPECT_TRUE(log.data_.empty() && log.ends_.empty());
        EXPECT_FALSE(client.connection_error());
    }
}

TEST(Ruvia, http2_public_fatal_receive_errors_end_in_goaway) {
    {
        auto server = server_without_preface();
        EXPECT_EQ(server.feed("GET / HTTP/1.1\r\nHost: example.test\r\n\r\n"), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::protocol_error);
        const auto g = goaway_frames(ruvia::test::drain_output(server));
        ASSERT_EQ(g.size(), 1U);
        EXPECT_EQ(g[0].error_code_, static_cast<std::uint32_t>(ruvia::http2_error_code::protocol_error));
    }
    {
        // CVE-2024-27316: unbounded CONTINUATION flood ends with ENHANCE_YOUR_CALM.
        auto server = started_server({.settings_ = {.max_non_progress_frames_ = 4000}});
        auto wire = ping_frame() + make_frame(ruvia::http2_frame_type::headers, 0, 1);
        for (int i = 0; i != 1025; ++i) {
            append_frame(wire, ruvia::http2_frame_type::continuation, 0, 1);
        }
        EXPECT_EQ(server.feed(wire), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::enhance_your_calm);
        // The incomplete request was admitted, but queued control work
        // must not resume after a fatal receive error.
        EXPECT_EQ(ruvia::test::drain_output(server), goaway_frame_wire(1, ruvia::http2_error_code::enhance_your_calm));
        server.terminate(ruvia::http2_error_code::internal_error);
        EXPECT_FALSE(server.wants_write());
    }
}

TEST(Ruvia, http2_termination_preserves_native_allocation_exception_and_stays_terminal) {
    struct allocation_failure {};
    bool fail = false;
    ruvia::http_codec_memory memory(SIZE_MAX, {
                                                  &fail,
                                                  [](std::size_t bytes, std::size_t alignment, void* context) -> void* {
        if (*static_cast<bool*>(context)) {
            throw allocation_failure{};
        }
        return ::operator new(bytes, std::align_val_t{alignment});
    },
                                                  [](void* pointer, std::size_t, std::size_t alignment, void*) noexcept {
        ::operator delete(pointer, std::align_val_t{alignment});
    },
                                              });
    auto server = started_server({.memory_ = {.budget_ = &memory}});
    fail = true;
    EXPECT_THROW(server.terminate(ruvia::http2_error_code::cancel), allocation_failure);
    fail = false;
    EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::cancel);
    server.terminate(ruvia::http2_error_code::internal_error);
    EXPECT_FALSE(server.wants_write());
}

TEST(Ruvia, http2_public_data_credit_merge_contracts) {
    // 1. Linear merge on same stream keeps credit held until final destruction.
    {
        auto client = prepared_client();
        auto wire = client_response_wire("x", false, false);
        append_frame(wire, ruvia::http2_frame_type::data, flag_end_stream, 1, "x");
        ASSERT_EQ(client.feed(wire), ruvia::http2_feed_status::accepted);
        (void)ruvia::test::drain_output(client);
        (void)client.next_event();
        auto c1 = std::move(*client.next_event()->data()).take_credit();
        auto c2 = std::move(*client.next_event()->data()).take_credit();
        c1.merge(std::move(c2));
        EXPECT_TRUE(c1.valid() && !c2.valid());
        ASSERT_TRUE(client.next_event()->message_end());
        EXPECT_FALSE(client.wants_write());
        (void)ruvia::http_received_data_credit(std::move(c1));
        EXPECT_EQ(client.submit_reset(1, ruvia::http2_error_code::cancel), ruvia::http_submit_status::closed);
    }
    // 2. Merging credits from different connections throws and leaves both valid.
    {
        auto c1_conn = prepared_client(), c2_conn = prepared_client();
        auto w1 = settings_frame(), w2 = settings_frame();
        append_response(w1, 1, "200", "a");
        append_response(w2, 1, "200", "b");
        auto cr1 = std::move(feed_and_log(c1_conn, w1, true).log_.held_credit_);
        auto cr2 = std::move(feed_and_log(c2_conn, w2, true).log_.held_credit_);
        ASSERT_TRUE(cr1 && cr2);
        EXPECT_THROW(cr1->merge(std::move(*cr2)), std::exception);
        EXPECT_TRUE(cr1->valid() && cr2->valid());
    }
    // 3. Merging credits from different streams throws and leaves both valid.
    {
        auto client = prepared_client();
        ASSERT_TRUE(client.submit_request_head({.authority_ = "example.test", .target_ = "/two"}).has_value());
        auto wire = settings_frame();
        append_response(wire, 1, "200", "a");
        append_response(wire, 3, "200", "b");
        ASSERT_EQ(client.feed(wire), ruvia::http2_feed_status::accepted);
        (void)client.next_event();
        auto cr1 = std::move(*client.next_event()->data()).take_credit();
        (void)client.next_event();
        (void)client.next_event();
        auto cr2 = std::move(*client.next_event()->data()).take_credit();
        EXPECT_THROW(cr1.merge(std::move(cr2)), std::exception);
        EXPECT_TRUE(cr1.valid() && cr2.valid());
    }
}

TEST(Ruvia, http2_public_request_trailers_lifetime_filtering_and_window_update) {
    // 1. Request headers remain valid while trailers arrive; trailers do not merge into head.
    {
        auto server = ruvia::http2_connection::server({});
        const std::string init_val(700, 'a'), trail_val(3000, 'b');
        const auto w1 = client_preface() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers, 1, request_block("POST", "/", {{"x-initial", init_val}}));
        ASSERT_EQ(server.feed(w1), ruvia::http2_feed_status::accepted);
        auto req_ev = server.next_event();
        ASSERT_TRUE(req_ev && req_ev->request_head());
        const auto built = req_ev->request_head()->build_request();
        const auto borrowed = built.header("x-initial");
        EXPECT_EQ(borrowed, init_val);

        auto [st, log] = feed_and_log(server, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 1, encode_headers({{"x-trailer", trail_val}})));
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        EXPECT_EQ(borrowed, init_val);
        EXPECT_FALSE(request_header(*req_ev->request_head(), "x-trailer"));
        ASSERT_EQ(log.ends_.size(), 1U);
        EXPECT_EQ(log.ends_[0].trailers_.front().value(), trail_val);
    }

    // 2. Trailer declaration never authorizes forbidden actual trailers; connection-specific resets stream.
    for (const std::string_view forbidden : {"content-length", "host", "cache-control", "connection", "te"}) {
        const bool malformed = forbidden == "connection" || forbidden == "te";
        auto wire = client_preface();
        append_header_section(wire, 1, request_block("POST", "/", {{"content-length", "3"}, {"trailer", "Content-Length, Host, bad field"}}), false, true);
        append_frame(wire, ruvia::http2_frame_type::data, 0, 1, "abc");
        const auto value = forbidden == "host" ? "other.test" : (forbidden == "te" ? "trailers" : "99");
        append_header_section(wire, 1, encode_headers({{"x-checksum", "kept"}, {forbidden, value}}), true, true);
        append_header_section(wire, 3, request_block("GET", "/next"), true, false);
        auto server = ruvia::http2_connection::server({});
        auto [st, log] = feed_and_log(server, wire);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        ASSERT_EQ(log.requests_.size(), 2U);
        EXPECT_EQ(log.text(1), "abc");
        EXPECT_EQ(log.closes_.size(), malformed ? 1U : 0U);
        EXPECT_EQ(log.ended(1), !malformed);
        EXPECT_TRUE(log.ended(3));
        if (!malformed) {
            ASSERT_EQ(log.ends_[0].trailers_.size(), 1U);
            EXPECT_EQ(log.ends_[0].trailers_.front().value(), "kept");
        }
        EXPECT_EQ(request_header(log.requests_[0], "Host"), "example.test");
        EXPECT_EQ(submit_buffered_response(server, 3, ruvia::http_response{}), ruvia::http_submit_status::accepted);
    }

    // 3. Stream WINDOW_UPDATE adjusts only that stream's send window; http_request_trailers adopts filtered trailers.
    {
        http2_pair peers;
        const std::array headers{ruvia::http_header_view{"content-type", "text/plain"}};
        const auto id = peers.send_request({.method_ = "POST", .authority_ = "example.test", .target_ = "/progress", .headers_ = headers, .content_ = ruvia::http_request_content_plan::streaming()});
        drain_events(peers.server_);
        const auto before = peers.server_.send_window_state(id);
        ASSERT_TRUE(before.has_value());
        const auto wu = window_update_frame(id, 1024);
        ASSERT_EQ(peers.server_.feed(wu), ruvia::http2_feed_status::accepted);
        const auto after = peers.server_.send_window_state(id);
        EXPECT_EQ(after->connection_window_, before->connection_window_);
        EXPECT_EQ(after->stream_window_, before->stream_window_ + 1024);

        auto [st, log] = feed_and_log(peers.server_, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, id, encode_headers({{"x-checksum", "abc123"}, {"content-length", "0"}})));
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        ASSERT_EQ(log.ends_.size(), 1U);
        ruvia::http_request_trailers trailers;
        EXPECT_EQ(trailers.append_received(std::move(log.ends_[0].trailers_)), ruvia::http_request_trailer_status::accepted);
        EXPECT_EQ(trailers.field("x-checksum"), "abc123");
        EXPECT_FALSE(trailers.field("content-length").has_value());
    }
}

TEST(RuviaHttpPublicApi, http2_fingerprint_collector_formats_settings_window_priority_and_pseudo_order) {
    ruvia::http2_fingerprint_collector collector;
    auto server = ruvia::http2_connection::server({.observers_ = collector.observers()});
    std::string settings;
    append_setting(settings, 1, 65536);
    append_setting(settings, 2, 0);
    append_setting(settings, 4, 6291456);
    append_setting(settings, 6, 262144);
    auto wire = client_preface(settings) + window_update_frame(0, 15663105);
    append_frame(wire, ruvia::http2_frame_type::priority, 0, 3, priority_payload(0, 201, false));
    const auto block = encode_headers({{":method", "CONNECT"}, {":authority", "example.test:443"}, {":scheme", "https"}, {":path", "/chat"}, {":protocol", "websocket"}, {"user-agent", "Ruvia"}});
    append_frame(wire, ruvia::http2_frame_type::headers, flag_end_headers, 1, block);
    ASSERT_EQ(feed_wire(server, wire), ruvia::http2_feed_status::accepted);
    EXPECT_TRUE(collector.complete());
    EXPECT_FALSE(collector.failed());
    EXPECT_EQ(collector.fingerprint(), "1:65536;2:0;4:6291456;6:262144|15663105|3:0:0:201|m,a,s,p,p");
}

TEST(Ruvia, http2_fingerprint_collector_enforces_remaining_byte_budget_without_underflow) {
    ruvia::http2_fingerprint_collector collector({.max_frames_ = 32, .max_bytes_ = 16});
    collector.observe_frame({.payload_length_ = 4, .type_ = ruvia::http2_frame_type::window_update, .window_increment_ = 1});
    ASSERT_FALSE(collector.failed());
    collector.observe_frame({.type_ = ruvia::http2_frame_type::window_update, .window_increment_ = 1});
    EXPECT_TRUE(collector.failed());

    using phase = ruvia::http_field_observation_phase;
    collector.reset();
    collector.observe_frame({.type_ = ruvia::http2_frame_type::settings});
    collector.observe_field({.stream_id_ = 1, .phase_ = phase::field, .name_ = ":method"});
    collector.observe_field({.stream_id_ = 1, .phase_ = phase::end});
    EXPECT_EQ(collector.fingerprint(), "|00|0|m");  // 9 framing bytes + 7 field bytes
    collector.reset();
    collector.observe_frame({.type_ = ruvia::http2_frame_type::settings});
    collector.observe_field({.stream_id_ = 1, .phase_ = phase::field, .name_ = ":method", .value_ = "x"});
    EXPECT_TRUE(collector.failed());
}

TEST(Ruvia, http2_connection_native_memory_budget_and_escaped_credit_safety) {
    EXPECT_THROW((void)ruvia::http2_connection::server({.memory_ = {.max_bytes_ = 0}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http2_connection::server({.memory_ = {.max_bytes_ = 64}}), std::bad_alloc);

    // 1. Live native memory is tracked and dropping head event keeps stream open for body/response.
    {
        http2_pair peers;
        const auto baseline = peers.server_.live_native_memory_bytes();
        EXPECT_GT(baseline, 0U);
        const std::string big(2048, 'k'), cookie = "sid=" + std::string(1024, 'c');
        const std::array headers{ruvia::http_header_view{"content-type", "application/octet-stream"}, ruvia::http_header_view{"x-large-a", big}, ruvia::http_header_view{"cookie", cookie}};
        const auto id = peers.send_request({.method_ = "POST", .authority_ = "example.test", .target_ = "/stream", .headers_ = headers, .content_ = ruvia::http_request_content_plan::streaming(5)});
        auto head = take_request_head(peers.server_);
        ASSERT_TRUE(head.has_value());
        EXPECT_EQ(head->declared_content_length(), 5U);
        EXPECT_EQ(request_header(*head, "x-large-a"), big);
        head.reset();

        ASSERT_EQ(peers.client_.submit_data(id, "hello", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
        peers.to_server();
        const auto log = drain_log(peers.server_);
        EXPECT_EQ(log.sequence_, "DE");
        EXPECT_EQ(log.text(id), "hello");
        ruvia::http_response resp;
        resp.status(ruvia::http_status::no_content);
        EXPECT_TRUE(peers.server_.submit_response_head(id, resp).has_value());
        EXPECT_GE(peers.server_.live_native_memory_bytes(), baseline);
    }

    // 2. Escaped received_data_credit outlives connection and custom http_codec_memory without UAF.
    std::optional<ruvia::http_received_data_credit> escaped;
    {
        struct memory_probe final {
            std::size_t live_{0};
            bool alive_{true};
            ~memory_probe() {
                alive_ = false;
            }
            static void* alloc(std::size_t n, std::size_t align, void* ctx) {
                auto& s = *static_cast<memory_probe*>(ctx);
                if (!s.alive_) {
                    std::terminate();
                }
                void* p = ::operator new(n, std::align_val_t{align});
                s.live_ += n;
                return p;
            }
            static void dealloc(void* p, std::size_t n, std::size_t align, void* ctx) noexcept {
                auto& s = *static_cast<memory_probe*>(ctx);
                if (!s.alive_) {
                    std::terminate();
                }
                s.live_ -= n;
                ::operator delete(p, n, std::align_val_t{align});
            }
        } probe;
        {
            ruvia::http_codec_memory mem(4 * 1024 * 1024, {&probe, &memory_probe::alloc, &memory_probe::dealloc});
            {
                http2_pair peers({}, {.memory_ = {.budget_ = &mem}});
                EXPECT_GT(mem.live_bytes(), 0U);
                const std::array headers{ruvia::http_header_view{"content-type", "text/plain"}};
                const auto id = peers.send_request({.method_ = "POST", .authority_ = "example.test", .target_ = "/credit-escape", .headers_ = headers, .content_ = ruvia::http_request_content_plan::streaming(11)});
                ASSERT_TRUE(take_request_head(peers.server_).has_value());
                ASSERT_EQ(peers.client_.submit_data(id, "escaped-pay", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
                peers.to_server();
                auto log = drain_log(peers.server_, /*hold_credit=*/true);
                ASSERT_TRUE(log.held_credit_ && log.held_credit_->valid());
                escaped.emplace(std::move(*log.held_credit_));
                ASSERT_TRUE(escaped && escaped->valid());
            }
            EXPECT_EQ(mem.live_bytes(), 0U);
            EXPECT_EQ(probe.live_, 0U);
        }
    }
    EXPECT_TRUE(escaped && escaped->valid());
    escaped.reset();
}

TEST(Ruvia, http2_missing_frame_prefix_fails_at_the_last_frame_header_byte) {
    using type = ruvia::http2_frame_type;
    const std::array cases{
        make_frame(type::data, flag_padded, 1),
        make_frame(type::data, flag_padded | flag_end_stream, 1),
        make_frame(type::headers, flag_padded, 1),
        make_frame(type::headers, 0x20, 1, u32_bytes(0)),
        make_frame(type::headers, 0x28, 1, std::string(5, '\0')),
        make_frame(type::push_promise, 0, 1, std::string(3, '\0')),
        make_frame(type::push_promise, flag_padded, 1, u32_bytes(0)),
    };
    for (const auto& wire : cases) {
        auto client = client_without_preface({.enable_push_ = true});
        ASSERT_TRUE(client.submit_request_head({.authority_ = "example.test"}));
        auto prelude = settings_frame();
        append_header_section(prelude, 1, status_block("200"), false, false);
        const auto received = feed_and_log(client, prelude);
        ASSERT_EQ(received.status_, ruvia::http2_feed_status::accepted);
        ASSERT_EQ(received.log_.sequence_, "H");
        const auto header = std::string_view(wire).substr(0, ruvia::http2_frame_header_bytes);
        ASSERT_EQ(client.feed(header.substr(0, header.size() - 1)), ruvia::http2_feed_status::accepted);
        EXPECT_EQ(client.feed(header.substr(header.size() - 1)), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(client.connection_error(), ruvia::http2_error_code::frame_size_error);
        EXPECT_FALSE(client.header_block_in_progress());
    }
}

TEST(Ruvia, http2_header_fragment_budget_yields_to_frame_size_and_frame_sequence_errors) {
    const auto first = make_frame(ruvia::http2_frame_type::headers, flag_end_headers, 1, std::string(5000, '\0'));
    auto client = client_without_preface({.settings_ = {.max_header_list_size_ = 1024}});
    ASSERT_TRUE(client.submit_request_head({.authority_ = "example.test"}));
    EXPECT_EQ(client.feed(first), ruvia::http2_feed_status::protocol_failure);
    EXPECT_EQ(client.connection_error(), ruvia::http2_error_code::protocol_error);

    struct err_case {
        std::string tail_;
        ruvia::http2_error_code error_;
    };
    const std::array cases{
        err_case{make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 1, std::string(16385, '\0')), ruvia::http2_error_code::frame_size_error},
        err_case{make_frame(ruvia::http2_frame_type::continuation, flag_end_headers, 1, std::string(5000, '\0')), ruvia::http2_error_code::protocol_error},
        err_case{make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 0, std::string(5000, '\0')), ruvia::http2_error_code::protocol_error},
        err_case{make_frame(ruvia::http2_frame_type::headers, 0, 1, encode_headers({{":method", "GET"}})) + make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 3, std::string(5000, '\0')), ruvia::http2_error_code::protocol_error},
    };
    for (std::size_t i = 0; i < cases.size(); ++i) {
        SCOPED_TRACE(i);
        auto server = ruvia::http2_connection::server({.settings_ = {.max_header_list_size_ = 1024}});
        const auto wire = client_preface() + cases[i].tail_;
        EXPECT_EQ(server.feed(wire), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.connection_error(), cases[i].error_);
    }
}

#endif  // defined(RUVIA_ENABLE_HTTP2)
