#if defined(RUVIA_ENABLE_HTTP2)

// Server-side CONNECT data before accept/reject, graceful drain round trip,
// SETTINGS_ENABLE_CONNECT_PROTOCOL, pseudo-header order, frame metadata,
// wire observers, and extension frames (RFC 9113, RFC 8441, RFC 9298/9931).
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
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
#include "ruvia/http_response.h"
#include "ruvia/websocket_client_handshake.h"
#include "support/http2_hpack_fixture.h"

namespace {

using namespace ruvia::test::http2;
using pseudo_header = ruvia::http_request_pseudo_header;

ruvia::http2_connection websocket_client_connection() {
    auto client = ruvia::http2_connection::client({});
    EXPECT_EQ(feed_wire(client, settings_frame(setting_payload(ruvia::http2_setting_id::enable_connect_protocol, 1))), ruvia::http2_feed_status::accepted);
    drain_events(client);
    return client;
}

ruvia::http2_connection server_with_stream1_get() {
    auto server = server_without_preface();
    EXPECT_EQ(feed_wire(server, opening_wire() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 1, request_block("GET", "/"))), ruvia::http2_feed_status::accepted);
    EXPECT_TRUE(take_request_head(server).has_value());
    (void)take_frames(server);
    return server;
}

std::size_t advertised_receive_window(std::string_view output) {
    output.remove_prefix(ruvia::http2_client_preface.size());
    std::uint32_t conn_win = 65535, stream_win = 65535;
    while (const auto frame = next_frame(output)) {
        if (frame->is(ruvia::http2_frame_type::settings)) {
            for (std::size_t i = 0; i + 6 <= frame->payload_.size(); i += 6) {
                if (frame->payload_[i] == 0 && frame->payload_[i + 1] == 4) {
                    stream_win = read_u32(frame->payload_.substr(i + 2));
                }
            }
        } else if (frame->is(ruvia::http2_frame_type::window_update) && frame->header_.stream_id_ == 0) {
            conn_win += read_u32(frame->payload_) & 0x7fffffffU;
        }
    }
    return (std::min)(conn_win, stream_win);
}

void append_body(std::string& wire, std::size_t bytes) {
    const std::string chunk(16384, 'x');
    while (bytes != 0) {
        const auto count = (std::min)(bytes, chunk.size());
        append_frame(wire, ruvia::http2_frame_type::data, 0, 1, std::string_view(chunk).substr(0, count));
        bytes -= count;
    }
}

void encode_pseudo_header(std::string& block, pseudo_header header) {
    constexpr std::array<std::pair<std::string_view, std::string_view>, 5> table{{
        {":method", "GET"},
        {":scheme", "https"},
        {":authority", "example.test"},
        {":path", "/"},
        {":protocol", "websocket"},
    }};
    const auto& [name, value] = table[static_cast<std::size_t>(header)];
    ruvia::test::hpack_encoder::encode_header(block, name, value);
}

template <typename value_type>
concept settings_borrowable = requires(value_type&& value) { std::forward<value_type>(value).settings(); };
static_assert(settings_borrowable<const ruvia::http2_frame_metadata&>);
static_assert(!settings_borrowable<ruvia::http2_frame_metadata>);

struct metadata_log final {
    std::string kinds_;  // S=settings, W=window_update, P=priority, R=request_head
    std::vector<std::vector<ruvia::http2_setting_entry>> settings_;
    std::vector<std::pair<ruvia::http_stream_id, std::uint32_t>> windows_;
    std::vector<ruvia::http2_received_priority> priorities_;
    std::vector<std::vector<pseudo_header>> pseudos_;

    void drain(ruvia::http2_connection& conn) {
        while (auto ev = conn.next_event()) {
            if (const auto* s = ev->received_settings()) {
                std::vector<ruvia::http2_setting_entry> entries;
                for (std::size_t i = 0; i != s->size(); ++i) {
                    entries.push_back(s->at(i));
                }
                EXPECT_THROW((void)s->at(s->size()), std::out_of_range);
                settings_.push_back(std::move(entries));
                kinds_.push_back('S');
            } else if (const auto* w = ev->received_window_update()) {
                windows_.emplace_back(w->stream_id_, w->increment_);
                kinds_.push_back('W');
            } else if (const auto* p = ev->received_priority()) {
                priorities_.push_back(*p);
                kinds_.push_back('P');
            } else if (auto* r = ev->request_head()) {
                const auto v = r->request_view();
                EXPECT_TRUE(v.method_ == "GET" && v.scheme_ == "https" && v.authority_ == "example.test" && v.path_ == "/metadata");
                pseudos_.emplace_back(v.pseudo_header_order_.begin(), v.pseudo_header_order_.end());
                kinds_.push_back('R');
            }
        }
    }
};

struct wire_observation_log final {
    std::vector<ruvia::http2_frame_metadata> frames_;
    struct field final {
        std::uint64_t first_, frame_;
        ruvia::http_field_section section_;
        std::size_t index_;
        std::string name_, value_;
    };
    std::vector<field> fields_;
    std::size_t begins_{0}, ends_{0};

    static void frame(void* ctx, const ruvia::http2_frame_metadata& m) noexcept {
        static_cast<wire_observation_log*>(ctx)->frames_.push_back(m);
    }
    static void field(void* ctx, const ruvia::http2_field_metadata& m) noexcept {
        auto& log = *static_cast<wire_observation_log*>(ctx);
        if (m.phase_ == ruvia::http_field_observation_phase::begin) {
            ++log.begins_;
        } else if (m.phase_ == ruvia::http_field_observation_phase::end) {
            ++log.ends_;
        } else {
            log.fields_.push_back({m.first_frame_observation_sequence_, m.frame_observation_sequence_, m.section_, m.field_index_, std::string(m.name_), std::string(m.value_)});
        }
    }
};

}  // namespace

TEST(Ruvia, http2_connect_data_before_accept_is_held_and_delivered_as_tunnel_data) {
    for (const std::string_view protocol : {std::string_view{}, std::string_view{"connect-udp"}}) {
        auto server = server_without_preface();
        auto wire = opening_wire() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers, 1, connect_block(protocol));
        const std::string_view capsule("\x00\x05\x00ping", 7);
        append_frame(wire, ruvia::http2_frame_type::data, 0, 1, capsule);
        const std::string bulk(16384, 'e');
        std::string expected(capsule);
        for (int i = 0; i != 33; ++i) {
            append_frame(wire, ruvia::http2_frame_type::data, 0, 1, bulk);
            expected.append(bulk);
        }
        auto [st, log] = feed_and_log(server, wire, /*hold_credit=*/true);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        ASSERT_EQ(log.requests_.size(), 1U);
        EXPECT_TRUE(log.requests_[0].snapshot().connect_pending_ && !log.requests_[0].snapshot().initial_end_stream_ && log.closes_.empty());
        EXPECT_EQ(log.text(1), expected);
        ASSERT_TRUE(log.held_credit_ && log.held_credit_->valid());

        const auto before = take_frames(server);
        EXPECT_FALSE(has_frame(before, ruvia::http2_frame_type::rst_stream, 1) || has_frame(before, ruvia::http2_frame_type::window_update, 1) || has_frame(before, ruvia::http2_frame_type::window_update, 0));

        ASSERT_TRUE(server.submit_connect_response_head(1, ruvia::http_response{}).has_value());
        log.held_credit_.reset();
        const auto after = take_frames(server);
        EXPECT_TRUE(has_frame(after, ruvia::http2_frame_type::headers, 1) && has_frame(after, ruvia::http2_frame_type::window_update, 1) && has_frame(after, ruvia::http2_frame_type::window_update, 0));
        EXPECT_FALSE(has_frame(after, ruvia::http2_frame_type::rst_stream, 1));

        auto [ts, tlog] = feed_and_log(server, make_frame(ruvia::http2_frame_type::data, flag_end_stream, 1, "tail"));
        EXPECT_EQ(ts, ruvia::http2_feed_status::accepted);
        EXPECT_EQ(tlog.sequence_, "TX");
        EXPECT_EQ(tlog.text(1), "tail");
    }
}

TEST(Ruvia, http2_websocket_negotiation_owns_offer_fields) {
    auto client = websocket_client_connection();
    const ruvia::websocket_client_negotiation negotiation({});
    for (const auto& extra : {ruvia::http_header_view{"Sec-WebSocket-Protocol", "chat"}, ruvia::http_header_view{"sec-websocket-extensions", "permessage-deflate"}}) {
        const std::array fields{extra};
        EXPECT_TRUE(rejected_with(client.submit_websocket_request_head(negotiation, "https", "example.test", "/ws", fields), ruvia::http_submit_status::invalid_message));
    }

    // The generic API still accepts a complete application-supplied offer.
    constexpr std::array fields{ruvia::http_header_view{"sec-websocket-version", "13"}, ruvia::http_header_view{"sec-websocket-protocol", "chat"}};
    ASSERT_EQ(require_http2(client.submit_request_head({.method_ = "CONNECT", .protocol_ = "websocket", .authority_ = "example.test", .target_ = "/ws", .headers_ = fields})), 1U);
}

TEST(Ruvia, http2_masque_protocol_uses_registered_spelling_without_changing_other_extensions) {
    http2_pair peers;
    for (const auto& [protocol, expected] : {std::pair{"Connect-Udp", "connect-udp"}, std::pair{"CONNECT-IP", "connect-ip"}, std::pair{"Example", "Example"}}) {
        const auto id = peers.send_request({.method_ = "CONNECT", .protocol_ = protocol, .authority_ = "proxy.test", .target_ = "/tunnel"});
        const auto head = take_request_head(peers.server_);
        ASSERT_TRUE(head && head->stream_id() == id);
        EXPECT_EQ(head->protocol(), expected);
    }
}

TEST(Ruvia, http2_masque_failure_cancels_only_the_proxy_request) {
    http2_pair peers;
    const auto id = peers.send_request({.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "proxy.test", .target_ = "/udp"});
    drain_events(peers.server_);
    const auto other = peers.send_request();
    drain_events(peers.server_);

    const auto wire = make_frame(ruvia::http2_frame_type::headers, flag_end_headers, id, status_block("103")) +
        make_frame(ruvia::http2_frame_type::headers, flag_end_headers, id, status_block("403")) +
        make_frame(ruvia::http2_frame_type::data, 0, id, "late") +
        make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, other, status_block("200"));
    const auto fed = feed_and_log(peers.client_, wire);
    ASSERT_EQ(fed.status_, ruvia::http2_feed_status::accepted);
    ASSERT_EQ(fed.log_.sequence_, "IHCHE");
    EXPECT_EQ(fed.log_.closes_.front().stream_id(), id);
    EXPECT_EQ(fed.log_.closes_.front().error(), ruvia::http2_error_code::cancel);
    EXPECT_EQ(fed.log_.responses_.back().stream_id_, other);
    EXPECT_EQ(ruvia::test::drain_output(peers.client_), rst_stream_frame(id, ruvia::http2_error_code::cancel));
}

TEST(Ruvia, http2_tunnel_headers_retry_after_peer_limit_change) {
    for (const bool websocket : {false, true}) {
        http2_pair peers;
        ruvia::websocket_client_negotiation negotiation({});
        const auto open = [&] {
            return websocket ? peers.client_.submit_websocket_request_head(negotiation, "https", "example.test", "/ws")
                             : peers.client_.submit_request_head({.method_ = "CONNECT", .authority_ = "example.test:443"});
        };
        apply_peer_header_limit(peers.client_, 0);
        EXPECT_TRUE(rejected_with(open(), ruvia::http_submit_status::invalid_message));
        EXPECT_FALSE(peers.client_.wants_write());
        apply_peer_header_limit(peers.client_, 1024);
        ASSERT_EQ(require_http2(open()), 1U);
        peers.to_server();
        const auto head = take_request_head(peers.server_);
        ASSERT_TRUE(head.has_value());
        const auto request = head->build_request();
        apply_peer_header_limit(peers.server_, 0);
        if (websocket) {
            const auto validation = peers.server_.validate_websocket_handshake(1, request);
            ASSERT_TRUE(validation.has_value());
            EXPECT_TRUE(rejected_with(peers.server_.submit_websocket_handshake(1, request, validation), ruvia::http_response_head_error::invalid_message));
            EXPECT_FALSE(peers.server_.wants_write());
            apply_peer_header_limit(peers.server_, 1024);
            ASSERT_TRUE(peers.server_.submit_websocket_handshake(1, request, validation).has_value());
        } else {
            EXPECT_TRUE(rejected_with(peers.server_.submit_connect_response_head(1, {}), ruvia::http_response_head_error::invalid_message));
            EXPECT_FALSE(peers.server_.wants_write());
            apply_peer_header_limit(peers.server_, 1024);
            ASSERT_TRUE(peers.server_.submit_connect_response_head(1, {}).has_value());
        }
        peers.to_client();
        EXPECT_EQ(drain_log(peers.client_).sequence_, "H");
    }
}

TEST(Ruvia, http2_connect_tunnel_lifecycle_finish_rejection_and_extension_frames) {
    // 1. Early DATA+END_STREAM delivers tunnel_end on accept; finish_stream closes send half; extension frames ignored, HEADERS resets.
    {
        auto server = server_without_preface();
        auto [st, log] = feed_and_log(server, opening_wire() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers, 1, connect_block()) + make_frame(ruvia::http2_frame_type::data, flag_end_stream, 1, "hello"));
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        EXPECT_EQ(log.sequence_, "RT");
        EXPECT_EQ(log.text(1), "hello");
        EXPECT_THROW((void)server.finish_stream(1), std::logic_error);

        ASSERT_TRUE(server.submit_connect_response_head(1, ruvia::http_response{}).has_value());
        EXPECT_EQ(drain_log(server).sequence_, "X");
        EXPECT_EQ(server.stream_receive_status(1), ruvia::http2_stream_receive_status::ended);
        (void)take_frames(server);

        ASSERT_EQ(server.finish_stream(1), ruvia::http_finish_status::accepted);
        const auto fin_frames = take_frames(server);
        EXPECT_TRUE(std::ranges::any_of(fin_frames, [](const auto& f) {
            return f.is(ruvia::http2_frame_type::data) && f.header_.stream_id_ == 1 && (f.header_.flags_ & flag_end_stream) != 0 && f.payload_.empty();
        }));
        EXPECT_EQ(server.finish_stream(3), ruvia::http_finish_status::closed);
    }
    // 2. Accepted open tunnel ignores ALTSVC/ORIGIN/unknown extensions and resets HEADERS.
    {
        auto server = server_without_preface();
        ASSERT_EQ(feed_wire(server, opening_wire() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers, 1, connect_block())), ruvia::http2_feed_status::accepted);
        ASSERT_TRUE(take_request_head(server).has_value());
        ASSERT_TRUE(server.submit_connect_response_head(1, ruvia::http_response{}).has_value());
        (void)take_frames(server);

        const auto ext = make_frame(ruvia::http2_frame_type::alternative_service, 0, 1, std::string_view("\0\0h3", 4)) + make_frame(ruvia::http2_frame_type::origin, 0, 1) + make_frame(static_cast<ruvia::http2_frame_type>(0x21), 0, 1, "opaque") + make_frame(ruvia::http2_frame_type::data, 0, 1, "after");
        auto [st, log] = feed_and_log(server, ext);
        EXPECT_EQ(st, ruvia::http2_feed_status::accepted);
        EXPECT_EQ(log.sequence_, "T");
        EXPECT_EQ(log.text(1), "after");
        EXPECT_FALSE(server.stream_aborted(1) || has_frame(take_frames(server), ruvia::http2_frame_type::rst_stream, 1));

        ASSERT_EQ(feed_and_log(server, make_frame(ruvia::http2_frame_type::headers, flag_end_headers, 1, request_block("GET", "/"))).status_, ruvia::http2_feed_status::accepted);
        EXPECT_TRUE(has_frame(take_frames(server), ruvia::http2_frame_type::rst_stream, 1));
    }
    // 3. Late DATA + FIN after 403 CONNECT rejection is discarded while returning window credit.
    {
        auto server = server_without_preface();
        ASSERT_EQ(feed_wire(server, opening_wire() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers, 1, connect_block())), ruvia::http2_feed_status::accepted);
        const auto head = take_request_head(server);
        ASSERT_TRUE(head.has_value());
        ruvia::http_response rejected;
        rejected.status(ruvia::http_status::forbidden);
        ASSERT_TRUE(server.submit_response_head(1, rejected).has_value());
        (void)take_frames(server);

        std::string late;
        const std::string bulk(16384, 'l');
        for (int i = 0; i != 33; ++i) {
            append_frame(late, ruvia::http2_frame_type::data, 0, 1, bulk);
        }
        ASSERT_EQ(server.feed(late), ruvia::http2_feed_status::accepted);
        EXPECT_FALSE(server.next_event());
        const auto frames = take_frames(server);
        EXPECT_FALSE(has_frame(frames, ruvia::http2_frame_type::rst_stream, 1));
        EXPECT_TRUE(has_frame(frames, ruvia::http2_frame_type::window_update, 0) && has_frame(frames, ruvia::http2_frame_type::window_update, 1));
        EXPECT_EQ(feed_wire(server, make_frame(ruvia::http2_frame_type::data, flag_end_stream, 1)), ruvia::http2_feed_status::accepted);
        EXPECT_FALSE(has_frame(take_frames(server), ruvia::http2_frame_type::rst_stream, 1) || server.connection_error());
    }
}

TEST(Ruvia, http2_server_graceful_drain_ping_ack_stream_bound_and_peer_goaway) {
    // 1. Initial GOAWAY(2^31-1)+PING admits stream 3 until PING ACK finalizes GOAWAY(3) and ignores stream 5.
    {
        auto server = server_with_stream1_get();
        ASSERT_EQ(server.begin_drain(), ruvia::http_submit_status::accepted);
        EXPECT_TRUE(server.draining() && server.local_draining() && !server.peer_draining() && !server.drain_final());
        const auto init = take_frames(server);
        EXPECT_EQ(goaway_last_stream_ids(init), std::vector<std::uint32_t>{0x7fffffffU});
        std::optional<std::string> ping_data;
        for (const auto& f : init) {
            if (f.is(ruvia::http2_frame_type::ping) && (f.header_.flags_ & flag_ack) == 0) {
                ping_data = f.payload_;
            }
        }
        ASSERT_TRUE(ping_data.has_value());
        ASSERT_EQ(feed_wire(server, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 3, request_block("GET", "/"))), ruvia::http2_feed_status::accepted);
        ASSERT_EQ(take_request_head(server)->stream_id(), 3U);
        EXPECT_FALSE(has_frame(take_frames(server), ruvia::http2_frame_type::rst_stream, 3));

        ASSERT_EQ(feed_wire(server, ping_frame(*ping_data, /*ack=*/true)), ruvia::http2_feed_status::accepted);
        EXPECT_TRUE(server.drain_final() && !server.drained());
        EXPECT_EQ(goaway_last_stream_ids(take_frames(server)), std::vector<std::uint32_t>{3});

        EXPECT_EQ(feed_wire(server, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 5, request_block("GET", "/"))), ruvia::http2_feed_status::accepted);
        EXPECT_FALSE(server.next_event() || !take_frames(server).empty() || server.connection_error());
    }
    // 2. The round trip admits one window of requests even if IDs are skipped.
    for (const auto& [limit, stride] : {std::pair{1U, 2U}, std::pair{128U, 2U}, std::pair{2U, 8U}}) {
        auto server = ruvia::http2_connection::server({.settings_ = {.max_concurrent_streams_ = limit}});
        ASSERT_EQ(feed_wire(server, opening_wire()), ruvia::http2_feed_status::accepted);
        (void)take_frames(server);
        ASSERT_EQ(server.begin_drain(), ruvia::http_submit_status::accepted);
        (void)take_frames(server);
        const auto block = request_block("GET", "/");
        std::uint32_t id = 1;
        for (; id < stride * limit; id += stride) {
            ASSERT_EQ(feed_wire(server, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, id, block)), ruvia::http2_feed_status::accepted);
            ASSERT_TRUE(take_request_head(server).has_value());
            ASSERT_EQ(submit_buffered_response(server, id, ruvia::http_response{}), ruvia::http_submit_status::accepted);
            const auto f = take_frames(server);
            EXPECT_TRUE(goaway_last_stream_ids(f).empty() && !has_frame(f, ruvia::http2_frame_type::rst_stream, id));
        }
        EXPECT_FALSE(server.drain_final());
        ASSERT_EQ(feed_wire(server, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, id, block)), ruvia::http2_feed_status::accepted);
        EXPECT_TRUE(server.drain_final() && !server.next_event());
        const auto f = take_frames(server);
        EXPECT_EQ(goaway_last_stream_ids(f), std::vector<std::uint32_t>{id - stride});
        EXPECT_TRUE(has_frame(f, ruvia::http2_frame_type::rst_stream, id));
    }
    // 3. Peer GOAWAY finalizes server drain at once without PING (whether round-trip started or not).
    for (const bool started : {false, true}) {
        auto server = server_with_stream1_get();
        if (started) {
            ASSERT_EQ(server.begin_drain(), ruvia::http_submit_status::accepted);
            (void)take_frames(server);
        }
        ASSERT_EQ(feed_wire(server, goaway_frame_wire(0)), ruvia::http2_feed_status::accepted);
        drain_events(server);
        EXPECT_TRUE(server.drain_final());
        const auto f = take_frames(server);
        EXPECT_EQ(goaway_last_stream_ids(f), std::vector<std::uint32_t>{1});
        EXPECT_FALSE(has_frame(f, ruvia::http2_frame_type::ping, 0) || server.connection_error());
        EXPECT_EQ(server.local_draining(), started);
        EXPECT_TRUE(server.peer_draining());
        ASSERT_EQ(server.begin_drain(), ruvia::http_submit_status::accepted);
        ASSERT_EQ(server.finish_drain(), ruvia::http_submit_status::accepted);
        EXPECT_TRUE(server.local_draining() && server.peer_draining() && server.drain_final());
        EXPECT_TRUE(take_frames(server).empty());
        server.terminate(ruvia::http2_error_code::cancel);
        EXPECT_TRUE(server.local_draining() && server.peer_draining() && server.drain_final());
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::cancel);
    }
}

TEST(Ruvia, http2_drain_finish_client_and_error_contracts) {
    // 1. Server finish_drain() ends active round trip, skips PING directly from open, and is idempotent.
    {
        auto s1 = server_with_stream1_get();
        ASSERT_EQ(s1.begin_drain(), ruvia::http_submit_status::accepted);
        (void)take_frames(s1);
        ASSERT_EQ(feed_wire(s1, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 3, request_block("GET", "/"))), ruvia::http2_feed_status::accepted);
        EXPECT_EQ(take_request_head(s1)->stream_id(), 3U);
        EXPECT_EQ(s1.finish_drain(), ruvia::http_submit_status::accepted);
        EXPECT_TRUE(s1.drain_final());
        EXPECT_EQ(goaway_last_stream_ids(take_frames(s1)), std::vector<std::uint32_t>{3});
        EXPECT_EQ(s1.finish_drain(), ruvia::http_submit_status::accepted);
        EXPECT_TRUE(take_frames(s1).empty());
        EXPECT_EQ(feed_wire(s1, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 5, request_block("GET", "/"))), ruvia::http2_feed_status::accepted);
        EXPECT_FALSE(s1.next_event() || !take_frames(s1).empty());

        auto s2 = server_with_stream1_get();
        EXPECT_EQ(s2.finish_drain(), ruvia::http_submit_status::accepted);
        const auto f2 = take_frames(s2);
        EXPECT_EQ(goaway_last_stream_ids(f2), std::vector<std::uint32_t>{1});
        EXPECT_FALSE(has_frame(f2, ruvia::http2_frame_type::ping, 0));
    }
    // 2. Client drains in one step; healthy terminate is monotonic; fatal error returns closed.
    {
        auto client = client_without_preface();
        EXPECT_FALSE(client.peer_settings() || client.drained());
        EXPECT_EQ(client.begin_drain(), ruvia::http_submit_status::accepted);
        EXPECT_TRUE(client.drain_final() && client.drained());
        const auto f = take_frames(client);
        EXPECT_EQ(goaway_last_stream_ids(f), std::vector<std::uint32_t>{0});
        EXPECT_FALSE(has_frame(f, ruvia::http2_frame_type::ping, 0));

        auto healthy = started_server();
        EXPECT_EQ(healthy.begin_drain(), ruvia::http_submit_status::accepted);
        EXPECT_EQ(healthy.begin_drain(), ruvia::http_submit_status::accepted);
        EXPECT_EQ(healthy.finish_drain(), ruvia::http_submit_status::accepted);
        EXPECT_TRUE(healthy.drain_final() && healthy.drained());
        healthy.terminate(ruvia::http2_error_code::no_error);
        EXPECT_TRUE(healthy.drain_final() && !healthy.drained());

        auto failed = server_without_preface();
        EXPECT_EQ(feed_wire(failed, opening_wire() + settings_frame(setting_payload(ruvia::http2_setting_id::enable_connect_protocol, 2))), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(failed.begin_drain(), ruvia::http_submit_status::closed);
        EXPECT_EQ(failed.finish_drain(), ruvia::http_submit_status::closed);

        auto failed_client = client_without_preface();
        failed_client.terminate(ruvia::http2_error_code::protocol_error);
        EXPECT_FALSE(failed_client.drained());
        EXPECT_EQ(failed_client.submit_priority_update(1, {.urgency_ = 2}), ruvia::http_submit_status::closed);

        http2_pair aligned;
        EXPECT_EQ(aligned.server_.local_settings().max_concurrent_streams_, 128U);
        ASSERT_TRUE(aligned.client_.peer_settings().has_value());
        EXPECT_EQ(*aligned.client_.peer_settings(), *aligned.client_.peer_settings());
    }
}

TEST(Ruvia, http2_goaway_cannot_exclude_a_retired_processed_request) {
    for (const bool push : {false, true}) {
        http2_pair peers({.enable_push_ = true});
        ASSERT_EQ(peers.send_request(), 1U);
        drain_events(peers.server_);
        ASSERT_EQ(peers.send_request(), 3U);
        drain_events(peers.server_);
        if (push) {
            const auto promise = push_promise_frame(3, 2, request_block("GET", "/asset"));
            ASSERT_EQ(feed_and_log(peers.client_, promise).log_.sequence_, "P");
            ASSERT_EQ(peers.client_.submit_reset(3, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        } else {
            const auto response = make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 3, status_block("200"));
            ASSERT_EQ(feed_and_log(peers.client_, response).log_.sequence_, "HE");
        }
        // The peer already processed request 3. Its contradictory GOAWAY
        // cannot authorize a retry of request 1 just because 3 was retired.
        const auto result = feed_and_log(peers.client_, goaway_frame_wire(0));
        EXPECT_EQ(result.status_, ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(peers.client_.connection_error(), ruvia::http2_error_code::protocol_error);
        EXPECT_TRUE(result.log_.unprocessed_.empty());
    }
}

TEST(Ruvia, http2_goaway_cannot_exclude_a_response_crossing_a_client_reset) {
    for (const bool reset_before_headers : {true, false}) {
        auto client = client_without_preface();
        ASSERT_EQ(feed_wire(client, settings_frame()), ruvia::http2_feed_status::accepted);
        const ruvia::http_request_head_view request{.method_ = "POST", .authority_ = "example.test"};
        ASSERT_EQ(require_http2(client.submit_request_head(request)), 1U);
        ASSERT_EQ(require_http2(client.submit_request_head(request)), 3U);
        (void)take_frames(client);

        const auto headers = make_frame(ruvia::http2_frame_type::headers, flag_end_stream, 3, status_block("200"));
        if (!reset_before_headers) {
            ASSERT_EQ(client.feed(headers), ruvia::http2_feed_status::accepted);
        }
        ASSERT_EQ(client.submit_reset(3, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        const auto tail = make_frame(ruvia::http2_frame_type::continuation, flag_end_headers, 3);
        ASSERT_EQ(feed_wire(client, reset_before_headers ? headers + tail : tail), ruvia::http2_feed_status::accepted);
        EXPECT_FALSE(client.next_event());

        // The canceled response is discarded, but contradicts a claim that
        // no request was processed. Do not authorize replay of POST 1.
        const auto result = feed_and_log(client, goaway_frame_wire(0));
        EXPECT_EQ(result.status_, ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(client.connection_error(), ruvia::http2_error_code::protocol_error);
        EXPECT_TRUE(result.log_.unprocessed_.empty());
    }
}

TEST(Ruvia, http2_goaway_checks_stream_alt_svc_crossing_a_client_reset) {
    for (const auto id : {3U, 5U}) {
        auto client = client_without_preface();
        ASSERT_EQ(feed_wire(client, settings_frame()), ruvia::http2_feed_status::accepted);
        const ruvia::http_request_head_view request{.method_ = "POST", .authority_ = "example.test"};
        const auto first = client.submit_request_head(request);
        const auto second = client.submit_request_head(request);
        ASSERT_TRUE(first && second);
        ASSERT_EQ(*second, 3U);
        ASSERT_EQ(client.submit_reset(*second, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        (void)take_frames(client);

        const auto advertisement = make_frame(ruvia::http2_frame_type::alternative_service, 0, id, std::string_view("\0\0clear", 7));
        const auto result = feed_and_log(client, advertisement + goaway_frame_wire(0));
        EXPECT_TRUE(result.log_.altsvc_.empty());
        if (id == *second) {
            EXPECT_EQ(result.status_, ruvia::http2_feed_status::protocol_failure);
            EXPECT_EQ(client.connection_error(), ruvia::http2_error_code::protocol_error);
            EXPECT_TRUE(result.log_.unprocessed_.empty());
        } else {
            // An idle ID has no request to which the advertisement can apply.
            EXPECT_EQ(result.status_, ruvia::http2_feed_status::accepted);
            EXPECT_EQ(result.log_.unprocessed_, (std::vector<ruvia::http_stream_id>{*first}));
        }
    }
}

TEST(Ruvia, http2_client_descending_goaway_retries_only_unprocessed_requests) {
    using error_code = ruvia::http2_error_code;
    using submission = tl::expected<ruvia::http_stream_id, ruvia::http_submit_status>;
    constexpr ruvia::http_stream_id kept = 1, middle = 3, highest = 5;
    for (const auto& [refuse_middle, final_error] : std::array{std::pair{false, error_code::no_error}, std::pair{true, error_code::no_error}, std::pair{false, error_code::internal_error}}) {
        auto client = client_without_preface();
        ASSERT_EQ(feed_wire(client, settings_frame() + make_frame(ruvia::http2_frame_type::settings, flag_ack, 0)), ruvia::http2_feed_status::accepted);
        const ruvia::http_request_head_view req{.authority_ = "example.test"};
        for (const auto id : {kept, middle, highest}) {
            ASSERT_EQ(client.submit_request_head(req), submission{id});
        }
        (void)take_frames(client);

        const auto check_goaway = [&](std::uint32_t last, error_code code, std::optional<ruvia::http_stream_id> retry_id = std::nullopt) {
            auto [st, log] = feed_and_log(client, goaway_frame_wire(last, code));
            ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
            EXPECT_EQ(log.sequence_, retry_id ? "GU" : "G");
            EXPECT_EQ(log.goaways_[0].last_stream_id(), last);
            EXPECT_EQ(log.goaways_[0].error(), code);
            if (retry_id) {
                EXPECT_EQ(log.unprocessed_[0], *retry_id);
            }
        };
        ASSERT_NO_FATAL_FAILURE(check_goaway(0x7fffffffU, error_code::no_error));
        (void)take_frames(client);
        EXPECT_EQ(client.submit_request_head(req), submission(tl::unexpect, ruvia::http_submit_status::closed));

        ASSERT_EQ(feed_and_log(client, make_frame(ruvia::http2_frame_type::headers, flag_end_headers, kept, status_block("200"))).log_.sequence_, "H");
        ASSERT_NO_FATAL_FAILURE(check_goaway(middle, error_code::no_error, highest));
        if (refuse_middle) {
            const auto r = feed_and_log(client, rst_stream_frame(middle, error_code::refused_stream));
            EXPECT_EQ(r.log_.sequence_, "U");
            EXPECT_EQ(r.log_.unprocessed_[0], middle);
        }
        const auto finish = [&] {
            const auto d = feed_and_log(client, make_frame(ruvia::http2_frame_type::data, flag_end_stream, kept, "finished"));
            EXPECT_EQ(d.log_.sequence_, "DE");
            EXPECT_EQ(d.log_.text(kept), "finished");
        };
        if (final_error != error_code::no_error) {
            ASSERT_NO_FATAL_FAILURE(finish());
        }
        ASSERT_NO_FATAL_FAILURE(check_goaway(kept, final_error, refuse_middle ? std::nullopt : std::optional{middle}));
        if (final_error == error_code::no_error) {
            EXPECT_FALSE(client.drained());
            ASSERT_NO_FATAL_FAILURE(finish());
        }
        EXPECT_TRUE(client.drained() && !client.connection_error());
    }
}

TEST(Ruvia, http2_enable_connect_protocol_and_connect_content_length_rules) {
    // 1. RFC 8441 §3: client settings have no effect on the server; the
    // client rejects withdrawal by the server. Both reject invalid values.
    {
        auto server = server_without_preface();
        ASSERT_EQ(feed_wire(server, opening_wire() + settings_frame(setting_payload(ruvia::http2_setting_id::enable_connect_protocol, 1)) + settings_frame(setting_payload(ruvia::http2_setting_id::enable_connect_protocol, 0)) + make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 1, request_block("GET", "/"))), ruvia::http2_feed_status::accepted);
        EXPECT_TRUE(take_request_head(server).has_value() && goaway_last_stream_ids(take_frames(server)).empty());
        EXPECT_EQ(feed_wire(server, settings_frame(setting_payload(ruvia::http2_setting_id::enable_connect_protocol, 2))), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::protocol_error);

        for (const auto v : {2U, 0U}) {
            auto client = client_without_preface();
            EXPECT_EQ(feed_wire(client, settings_frame(setting_payload(ruvia::http2_setting_id::enable_connect_protocol, 1)) + settings_frame(setting_payload(ruvia::http2_setting_id::enable_connect_protocol, v))), ruvia::http2_feed_status::protocol_failure);
            EXPECT_EQ(client.connection_error(), ruvia::http2_error_code::protocol_error);
        }
        auto disabled = server_without_preface({.enable_connect_protocol_ = false});
        EXPECT_EQ(feed_wire(disabled, opening_wire() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers, 1, connect_block("websocket"))), ruvia::http2_feed_status::accepted);
        EXPECT_FALSE(take_request_head(disabled).has_value());
        EXPECT_TRUE(disabled.stream_aborted(1));
    }
    // Plain CONNECT and WebSocket allow CL: 0; Capsule Protocol forbids even zero.
    for (const std::string_view protocol : {std::string_view{}, std::string_view{"connect-udp"}}) {
        for (const std::string_view len : {std::string_view{"0"}, std::string_view{"3"}}) {
            auto server = server_without_preface();
            auto block = connect_block(protocol);
            ruvia::test::hpack_encoder::encode_header(block, "content-length", len);
            ASSERT_EQ(feed_wire(server, opening_wire() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers, 1, block)), ruvia::http2_feed_status::accepted);
            const bool accepted = protocol.empty() && len == "0";
            EXPECT_EQ(take_request_head(server).has_value(), accepted);
            EXPECT_EQ(has_frame(take_frames(server), ruvia::http2_frame_type::rst_stream, 1), !accepted);
        }
    }
    const std::string_view ws_close("\x88\x82\x00\x00\x00\x00\x03\xe8", 8);
    for (const int mode : {0, 1, 2}) {
        auto server = server_without_preface();
        auto block = connect_block("websocket");
        if (mode == 0) {
            ruvia::test::hpack_encoder::encode_header(block, "content-length", "0");
        }
        auto wire = opening_wire() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers, 1, block);
        if (mode == 1) {
            append_frame(wire, ruvia::http2_frame_type::data, flag_end_stream, 1, ws_close);
        } else if (mode == 2) {
            append_frame(wire, ruvia::http2_frame_type::data, 0, 1, ws_close);
            append_frame(wire, ruvia::http2_frame_type::data, flag_end_stream, 1);
        }
        auto [st, log] = feed_and_log(server, wire);
        ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
        EXPECT_EQ(log.text(1).size(), mode == 0 ? 0U : ws_close.size());
        const auto req = log.requests_[0].build_request();
        const auto val = server.validate_websocket_handshake(1, req);
        ASSERT_TRUE(val.has_value() && server.submit_websocket_handshake(1, req, val).has_value());
        if (mode != 0) {
            EXPECT_EQ(drain_log(server).sequence_, "X");
        }
    }
}

TEST(Ruvia, http2_public_receive_credit_restores_exact_window) {
    auto client = ruvia::http2_connection::client({});
    const auto win = advertised_receive_window(ruvia::test::drain_output(client));
    ASSERT_NE(win, 0U);
    ASSERT_TRUE(client.submit_request_head({.authority_ = "example.test"}).has_value());
    (void)ruvia::test::drain_output(client);

    auto wire = settings_frame() + make_frame(ruvia::http2_frame_type::settings, flag_ack, 0) + make_frame(ruvia::http2_frame_type::headers, flag_end_headers, 1, status_block("200"));
    append_body(wire, win);
    auto [st, log] = feed_and_log(client, wire, /*hold_credit=*/true);
    ASSERT_EQ(st, ruvia::http2_feed_status::accepted);
    EXPECT_EQ(ruvia::test::drain_output(client), make_frame(ruvia::http2_frame_type::settings, flag_ack, 0));
    log.held_credit_.reset();

    const auto updates = take_frames(client);
    ASSERT_EQ(updates.size(), 2U);
    EXPECT_TRUE(updates[0].is(ruvia::http2_frame_type::window_update) && read_u32(updates[0].payload_) == win);
    EXPECT_TRUE(updates[1].is(ruvia::http2_frame_type::window_update) && read_u32(updates[1].payload_) == win);
    EXPECT_NE(updates[0].header_.stream_id_, updates[1].header_.stream_id_);
    EXPECT_FALSE(client.wants_write());

    wire.clear();
    append_body(wire, win + 1);
    EXPECT_EQ(client.feed(wire), ruvia::http2_feed_status::protocol_failure);
    EXPECT_EQ(client.connection_error(), ruvia::http2_error_code::flow_control_error);
}

TEST(Ruvia, http2_request_pseudo_headers_preserve_wire_order_hpack_and_moves) {
    // 1. All 24 regular permutations + Host fallback + plain/extended CONNECT.
    std::array order{pseudo_header::method, pseudo_header::scheme, pseudo_header::authority, pseudo_header::path};
    do {
        auto server = ruvia::http2_connection::server();
        std::string block;
        for (const auto h : order) {
            encode_pseudo_header(block, h);
        }
        ASSERT_EQ(feed_wire(server, opening_wire() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 1, block)), ruvia::http2_feed_status::accepted);
        const auto head = take_request_head(server);
        ASSERT_TRUE(head.has_value());
        EXPECT_TRUE(std::ranges::equal(head->request_view().pseudo_header_order_, order));
    } while (std::next_permutation(order.begin(), order.end()));

    {
        auto server = ruvia::http2_connection::server();
        constexpr std::array host_order{pseudo_header::path, pseudo_header::method, pseudo_header::scheme};
        std::string block;
        for (const auto h : host_order) {
            encode_pseudo_header(block, h);
        }
        ruvia::test::hpack_encoder::encode_header(block, "host", "example.test");
        ASSERT_EQ(feed_wire(server, opening_wire() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 1, block)), ruvia::http2_feed_status::accepted);
        const auto head = take_request_head(server);
        ASSERT_TRUE(head.has_value());
        EXPECT_EQ(head->request_view().authority_, "example.test");
        EXPECT_TRUE(std::ranges::equal(head->request_view().pseudo_header_order_, host_order));
    }

    for (const bool extended : {false, true}) {
        auto server = server_without_preface();
        std::string block;
        if (extended) {
            encode_pseudo_header(block, pseudo_header::protocol);
            encode_pseudo_header(block, pseudo_header::path);
            encode_pseudo_header(block, pseudo_header::scheme);
        }
        block += encode_headers({{":authority", "example.test:443"}, {":method", "CONNECT"}});
        if (extended) {
            ruvia::test::hpack_encoder::encode_header(block, "sec-websocket-version", "13");
        }
        ASSERT_EQ(feed_wire(server, opening_wire() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers, 1, block)), ruvia::http2_feed_status::accepted);
        const auto head = take_request_head(server);
        ASSERT_TRUE(head.has_value());
        constexpr std::array ext{pseudo_header::protocol, pseudo_header::path, pseudo_header::scheme, pseudo_header::authority, pseudo_header::method};
        EXPECT_TRUE(std::ranges::equal(head->request_view().pseudo_header_order_, std::span(ext).subspan(extended ? 0 : 3)));
    }

    // 2. Huffman + dynamic index 62 across all CONTINUATION split points + failed stream keeps HPACK sync.
    const std::string huff("\x82\x86\x84\x41\x8c\xf1\xe3\xc2\xe5\xf2\x3a\x6b\xa0\xab\x90\xf4\xff", 17);
    constexpr std::array first_order{pseudo_header::method, pseudo_header::scheme, pseudo_header::path, pseudo_header::authority};
    constexpr std::array idx_order{pseudo_header::authority, pseudo_header::path, pseudo_header::scheme, pseudo_header::method};
    for (std::size_t split = 0; split <= huff.size(); ++split) {
        auto server = ruvia::http2_connection::server();
        (void)feed_wire(server, opening_wire() + make_frame(ruvia::http2_frame_type::headers, flag_end_stream, 1, std::string_view(huff).substr(0, split)));
        EXPECT_FALSE(server.next_event());
        ASSERT_EQ(feed_wire(server, make_frame(ruvia::http2_frame_type::continuation, flag_end_headers, 1, std::string_view(huff).substr(split))), ruvia::http2_feed_status::accepted);
        const auto h1 = take_request_head(server);
        ASSERT_TRUE(h1 && h1->request_view().authority_ == "www.example.com" && std::ranges::equal(h1->request_view().pseudo_header_order_, first_order));
        ASSERT_EQ(feed_wire(server, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 3, "\xbe\x84\x87\x82")), ruvia::http2_feed_status::accepted);
        const auto h3 = take_request_head(server);
        ASSERT_TRUE(h3 && h3->request_view().authority_ == "www.example.com" && std::ranges::equal(h3->request_view().pseudo_header_order_, idx_order));
    }
    {
        auto server = ruvia::http2_connection::server();
        ASSERT_EQ(feed_wire(server, opening_wire() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 1, std::string_view("\x82\x82\x44\x07/synced", 11))), ruvia::http2_feed_status::accepted);
        EXPECT_FALSE(take_request_head(server));
        EXPECT_TRUE(server.stream_aborted(1));
        std::string indexed("\xbe\x87\x82", 3);
        encode_pseudo_header(indexed, pseudo_header::authority);
        ASSERT_EQ(feed_wire(server, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 3, indexed)), ruvia::http2_feed_status::accepted);
        const auto h3 = take_request_head(server);
        ASSERT_TRUE(h3 && h3->request_view().path_ == "/synced");
    }

    // 3. Head views survive connection move/destruction; locally synthesized push has empty pseudo order.
    std::optional<ruvia::http_stream_request_head_event> escaped;
    ruvia::http_stream_request_view saved;
    constexpr std::array move_order{pseudo_header::authority, pseudo_header::path, pseudo_header::method, pseudo_header::scheme};
    {
        auto server = ruvia::http2_connection::server({});
        std::string block;
        for (const auto h : move_order) {
            encode_pseudo_header(block, h);
        }
        ruvia::test::hpack_encoder::encode_header(block, "accept", "text/html");
        ASSERT_EQ(feed_wire(server, opening_wire() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 1, block) + rst_stream_frame(1, ruvia::http2_error_code::cancel)), ruvia::http2_feed_status::accepted);
        auto received = take_request_head(server);
        ASSERT_TRUE(received.has_value());
        escaped.emplace(std::move(*received));
        saved = escaped->request_view();
        auto moved = std::move(server);
        ASSERT_EQ(feed_wire(moved, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 3, block)), ruvia::http2_feed_status::accepted);
        ASSERT_TRUE(take_request_head(moved).has_value());
    }
    EXPECT_TRUE(saved.method_ == "GET" && saved.authority_ == "example.test" && std::ranges::equal(saved.pseudo_header_order_, move_order));
    EXPECT_EQ(request_header(*escaped, "accept"), "text/html");

    http2_pair peers({.enable_push_ = true});
    const auto pid = peers.send_request();
    ASSERT_TRUE(take_request_head(peers.server_).has_value());
    const auto pushed = peers.server_.submit_push_request(pid, {.authority_ = "example.test", .target_ = "/asset"});
    ASSERT_TRUE(pushed && pushed->request_view().pseudo_header_order_.empty());
}

TEST(Ruvia, http2_request_path_non_http_and_target_policy_rules) {
    // 1. A non-HTTP(S) scheme allows an empty path component, not a relative path.
    {
        http2_pair peers;
        EXPECT_EQ(peers.client_.submit_request_head({.scheme_ = "custom", .authority_ = "example.test", .target_ = "relative"}), tl::unexpected(ruvia::http_submit_status::invalid_message));
        (void)peers.send_request({.scheme_ = "custom", .authority_ = "example.test", .target_ = "?q=value"});
        const auto query_head = take_request_head(peers.server_);
        ASSERT_TRUE(query_head);
        EXPECT_EQ(query_head->request_view().path_, "?q=value");
        (void)peers.send_request({.scheme_ = "custom", .authority_ = "example.test", .target_ = ""});
        const auto empty_path_head = take_request_head(peers.server_);
        ASSERT_TRUE(empty_path_head.has_value());
        const auto empty_path_req = empty_path_head->build_request();
        EXPECT_TRUE(empty_path_req.path().empty());
        (void)peers.send_request({.method_ = "CONNECT", .protocol_ = "example", .scheme_ = "custom", .authority_ = "example.test", .target_ = ""});
        const auto ext = take_request_head(peers.server_);
        ASSERT_TRUE(ext && ext->snapshot().connect_pending_ && ext->request_view().path_.empty());
        EXPECT_EQ(peers.client_.submit_request_head({.method_ = "CONNECT", .protocol_ = "connect-udp", .scheme_ = "custom", .authority_ = "example.test", .target_ = "?h=host&p=53"}), tl::unexpected(ruvia::http_submit_status::invalid_message));
    }
    for (const auto& [proto, scheme, path] : std::array<std::tuple<std::string_view, std::string_view, std::optional<std::string_view>>, 4>{{{"example", "custom", std::nullopt}, {"example", "https", ""}, {"websocket", "custom", ""}, {"connect-ip", "custom", "?target=*"}}}) {
        auto server = server_without_preface();
        auto block = encode_headers({{":method", "CONNECT"}, {":protocol", proto}, {":scheme", scheme}, {":authority", "example.test"}});
        if (path) {
            ruvia::test::hpack_encoder::encode_header(block, ":path", *path);
        }
        if (proto == "websocket") {
            ruvia::test::hpack_encoder::encode_header(block, "sec-websocket-version", "13");
        }
        EXPECT_EQ(feed_wire(server, opening_wire() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers, 1, block)), ruvia::http2_feed_status::accepted);
        EXPECT_FALSE(take_request_head(server).has_value());
        EXPECT_TRUE(server.stream_aborted(1));
    }

    // 2. strict_rfc3986 vs proxy_preserve_utf8 policy on server & client.
    using policy = ruvia::http_request_target_policy;
    const auto feed_req = [](policy p, std::string_view method, std::string_view scheme, std::string_view path) -> std::optional<std::string> {
        auto server = ruvia::http2_connection::server({.settings_ = {.request_target_policy_ = p}});
        auto block = encode_headers({{":method", method}, {":scheme", scheme}});
        if (path != "*") {
            ruvia::test::hpack_encoder::encode_header(block, ":authority", "example.test");
        }
        ruvia::test::hpack_encoder::encode_header(block, ":path", path);
        EXPECT_EQ(feed_wire(server, opening_wire() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 1, block)), ruvia::http2_feed_status::accepted);
        if (const auto h = take_request_head(server)) {
            return std::string(h->request_view().path_);
        }
        EXPECT_TRUE(server.stream_aborted(1));
        return std::nullopt;
    };
    constexpr std::string_view utf8_path = "/\xE6\x96\x87\xE6\xA1\xA3/[v1]?k=\xE5\x80\xBC|2";
    for (const std::string_view bad : {"", "?q=value", "relative", "/a b", "/a#frag", "/%ZZ", "/\xE4\xB8\xAD\xE6\x96\x87", "*"}) {
        EXPECT_FALSE(feed_req(policy::strict_rfc3986, "GET", "https", bad).has_value()) << bad;
    }
    EXPECT_EQ(feed_req(policy::strict_rfc3986, "OPTIONS", "https", "*"), "*");
    EXPECT_FALSE(feed_req(policy::strict_rfc3986, "GET", "custom", "relative"));
    EXPECT_EQ(feed_req(policy::strict_rfc3986, "GET", "custom", "//nested"), "//nested");
    EXPECT_EQ(feed_req(policy::proxy_preserve_utf8, "GET", "https", utf8_path), utf8_path);
    for (const std::string_view bad : {"relative", "/a b", "/a#frag", "/%00", "/\x80", "/\xE2\x82"}) {
        EXPECT_FALSE(feed_req(policy::proxy_preserve_utf8, "GET", "https", bad).has_value()) << bad;
    }
    EXPECT_EQ(ruvia::http2_connection::client().submit_request_head({.authority_ = "example.test", .target_ = utf8_path}), tl::unexpected(ruvia::http_submit_status::invalid_message));
    EXPECT_TRUE(ruvia::http2_connection::client({.settings_ = {.request_target_policy_ = policy::proxy_preserve_utf8}}).submit_request_head({.authority_ = "example.test", .target_ = utf8_path}).has_value());
    EXPECT_THROW((void)ruvia::http2_connection::server({.settings_ = {.request_target_policy_ = static_cast<policy>(99)}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http2_connection::client({.settings_ = {.request_target_policy_ = static_cast<policy>(99)}}), std::invalid_argument);
}

TEST(Ruvia, http2_request_authority_respects_scheme_and_path_in_both_directions) {
    http2_pair peers;
    for (const std::string_view scheme : {"ws", "WsS"}) {
        EXPECT_TRUE(rejected_with(peers.client_.submit_request_head({.scheme_ = scheme, .authority_ = "user@example.test"}), ruvia::http_submit_status::invalid_message));
        EXPECT_TRUE(rejected_with(peers.client_.submit_request_head({.scheme_ = scheme}), ruvia::http_submit_status::invalid_message));
    }
    EXPECT_TRUE(rejected_with(peers.client_.submit_request_head({.scheme_ = "custom", .target_ = "//nested"}), ruvia::http_submit_status::invalid_message));
    EXPECT_EQ(peers.send_request({.scheme_ = "custom", .authority_ = "user@example.test", .target_ = "//nested"}), 1U);
    const auto head = take_request_head(peers.server_);
    ASSERT_TRUE(head);
    EXPECT_EQ(head->authority(), "user@example.test");

    std::uint32_t id = 3;
    for (const auto& block : {encode_headers({{":method", "GET"}, {":authority", "user@example.test"}, {":scheme", "WSS"}, {":path", "/"}}), encode_headers({{":method", "GET"}, {":scheme", "ws"}, {":path", "/"}, {"host", ""}}), encode_headers({{":method", "GET"}, {":scheme", "custom"}, {":path", "//nested"}})}) {
        ASSERT_EQ(feed_wire(peers.server_, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, id, block)), ruvia::http2_feed_status::accepted);
        EXPECT_FALSE(take_request_head(peers.server_));
        EXPECT_EQ(ruvia::test::drain_output(peers.server_), rst_stream_frame(id, ruvia::http2_error_code::protocol_error));
        id += 2;
    }
    const auto host_only = encode_headers({{":method", "GET"}, {":scheme", "ws"}, {":path", "?q=1"}, {"host", "example.test"}});
    ASSERT_EQ(feed_wire(peers.server_, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, id, host_only)), ruvia::http2_feed_status::accepted);
    const auto fallback = take_request_head(peers.server_);
    ASSERT_TRUE(fallback);
    EXPECT_EQ(fallback->authority(), "example.test");
    EXPECT_EQ(fallback->path(), "?q=1");
}

TEST(Ruvia, http2_ftp_requires_a_host_but_preserves_userinfo_outside_host_fields) {
    http2_pair peers({.enable_push_ = true});
    EXPECT_TRUE(rejected_with(peers.client_.submit_request_head({.scheme_ = "ftp"}), ruvia::http_submit_status::invalid_message));
    EXPECT_TRUE(rejected_with(peers.client_.submit_request_head({.scheme_ = "FtP", .authority_ = "user@:21"}), ruvia::http_submit_status::invalid_message));
    const auto id = peers.send_request({.scheme_ = "ftp", .authority_ = "user@example.test"});
    ASSERT_EQ(id, 1U);
    const auto head = take_request_head(peers.server_);
    ASSERT_TRUE(head);
    const auto request = head->build_request();
    EXPECT_EQ(request.authority(), "user@example.test");
    EXPECT_FALSE(request.header("host"));

    const auto pushed = peers.server_.submit_push_request(id, {.scheme_ = "ftp", .authority_ = "user@example.test", .target_ = "/file"});
    ASSERT_TRUE(pushed);
    const auto promised = pushed->build_request();
    EXPECT_EQ(promised.authority(), "user@example.test");
    EXPECT_FALSE(promised.header("host"));
    peers.to_client();
    EXPECT_EQ(drain_log(peers.client_).sequence_, "P");

    // The host requirement also applies when :authority precedes :scheme.
    const auto block = encode_headers({{":method", "GET"}, {":authority", "user@"}, {":scheme", "FTP"}, {":path", "/"}});
    ASSERT_EQ(feed_wire(peers.server_, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 3, block)), ruvia::http2_feed_status::accepted);
    EXPECT_FALSE(take_request_head(peers.server_));
    EXPECT_EQ(ruvia::test::drain_output(peers.server_), rst_stream_frame(3, ruvia::http2_error_code::protocol_error));
}

TEST(Ruvia, http2_optional_authority_cannot_be_conveyed_by_host_alone) {
    http2_pair peers;
    constexpr std::array fields{ruvia::http_header_view{"host", "example.test"}};
    for (const auto source : {ruvia::http_request_field_source::generated, ruvia::http_request_field_source::forwarded}) {
        ruvia::http_request_head_view request{.scheme_ = "custom", .target_ = "/item", .headers_ = fields, .field_source_ = source};
        EXPECT_TRUE(rejected_with(peers.client_.submit_request_head(request), ruvia::http_submit_status::invalid_message));

        request.authority_ = "example.test";
        (void)peers.send_request(request);
        const auto head = take_request_head(peers.server_);
        ASSERT_TRUE(head);
        EXPECT_EQ(head->authority(), "example.test");
        EXPECT_EQ(request_header(*head, "host"), "example.test");
    }
}

TEST(Ruvia, http2_request_te_list_round_trips_with_exact_wire_budget) {
    http2_pair peers;
    constexpr std::uint32_t limit = std::string_view(":methodGET:schemehttps:authorityexample.test:path/tetrailers").size() + 5U * 32U;
    constexpr std::array repeated{ruvia::http_header_view{"TE", "TRAILERS , trailers"}};
    constexpr std::array mixed{ruvia::http_header_view{"TE", "trailers, gzip"}};
    apply_peer_header_limit(peers.client_, limit - 1);
    EXPECT_TRUE(rejected_with(peers.client_.submit_request_head({.authority_ = "example.test", .headers_ = repeated}), ruvia::http_submit_status::invalid_message));
    apply_peer_header_limit(peers.client_, limit);
    EXPECT_TRUE(rejected_with(peers.client_.submit_request_head({.authority_ = "example.test", .headers_ = mixed}), ruvia::http_submit_status::invalid_message));
    (void)peers.send_request({.authority_ = "example.test", .headers_ = repeated});
    const auto head = take_request_head(peers.server_);
    ASSERT_TRUE(head);
    EXPECT_EQ(request_header(*head, "te"), "trailers");
}

TEST(Ruvia, http2_file_target_rejects_non_host_authority_and_non_absolute_path) {
    http2_pair peers;
    std::uint32_t id = 1;
    for (const auto& [authority, path] : std::to_array<std::pair<std::string_view, std::string_view>>({{"host:80", "/item"}, {"user@host", "/item"}, {"host", ""}, {"host", "//item"}, {"host", "/item?"}})) {
        EXPECT_TRUE(rejected_with(peers.client_.submit_request_head({.scheme_ = "FiLe", .authority_ = authority, .target_ = path}), ruvia::http_submit_status::invalid_message));
        const auto block = encode_headers({{":method", "GET"}, {":authority", authority}, {":path", path}, {":scheme", "FiLe"}});
        ASSERT_EQ(feed_wire(peers.server_, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, id, block)), ruvia::http2_feed_status::accepted);
        EXPECT_FALSE(take_request_head(peers.server_));
        EXPECT_EQ(ruvia::test::drain_output(peers.server_), rst_stream_frame(id, ruvia::http2_error_code::protocol_error));
        id += 2;
    }
}

TEST(Ruvia, http2_empty_file_authority_round_trips_with_materialized_host) {
    http2_pair peers;
    (void)peers.send_request({.scheme_ = "file", .authority_ = "", .target_ = "/item"});
    const auto head = take_request_head(peers.server_);
    ASSERT_TRUE(head);
    const auto request = head->build_request();
    ASSERT_EQ(request.header("host"), "");

    for (const std::string_view scheme : {"https", "wss", "ftp"}) {
        EXPECT_TRUE(rejected_with(peers.client_.submit_request_head({.scheme_ = scheme, .authority_ = "", .headers_ = request.headers()}), ruvia::http_submit_status::invalid_message));
    }
    EXPECT_TRUE(rejected_with(peers.client_.submit_request_head({.scheme_ = "file", .authority_ = "example.test", .headers_ = request.headers()}), ruvia::http_submit_status::invalid_message));
    (void)peers.send_request({.scheme_ = "file", .authority_ = request.authority(), .target_ = request.path(), .headers_ = request.headers(), .field_source_ = ruvia::http_request_field_source::forwarded});
    const auto forwarded = take_request_head(peers.server_);
    ASSERT_TRUE(forwarded);
    EXPECT_EQ(forwarded->path(), "/item");
    EXPECT_EQ(forwarded->pseudo_header_order().size(), 4U);
    EXPECT_EQ(request_header(*forwarded, "host"), "");
}

TEST(Ruvia, http2_generated_request_without_authority_budgets_and_sends_empty_host) {
    http2_pair peers;
    const ruvia::http_request_head_view request{.method_ = "OPTIONS", .target_ = "*"};
    constexpr std::uint32_t limit = 4U * 32U + std::string_view(":methodOPTIONS:schemehttps:path*host").size();
    apply_peer_header_limit(peers.client_, limit - 1);
    EXPECT_TRUE(rejected_with(peers.client_.submit_request_head(request), ruvia::http_submit_status::invalid_message));
    apply_peer_header_limit(peers.client_, limit);
    EXPECT_EQ(peers.send_request(request), 1U);
    const auto head = take_request_head(peers.server_);
    ASSERT_TRUE(head);
    EXPECT_EQ(request_header(*head, "host"), "");
    EXPECT_TRUE(head->authority().empty());
    EXPECT_EQ(head->pseudo_header_order().size(), 3U);
}

TEST(Ruvia, http2_settings_validate_overwritten_values_before_acknowledging) {
    using id = ruvia::http2_setting_id;
    using error = ruvia::http2_error_code;
    using status = ruvia::http2_feed_status;
    struct setting_case final {
        id name_;
        std::uint32_t first_;
        std::uint32_t last_;
        error error_;
    };
    for (const auto& entry : std::array{
             setting_case{id::enable_push, 1, 0, error::protocol_error},
             setting_case{id::max_frame_size, 16383, 16384, error::protocol_error},
             setting_case{id::initial_window_size, 0x80000000U, 65535, error::flow_control_error},
             setting_case{id::enable_connect_protocol, 1, 0, error::protocol_error},
             setting_case{id::no_rfc7540_priorities, 2, 1, error::protocol_error},
         }) {
        auto client = client_without_preface();
        const auto wire = settings_frame(setting_payload(entry.name_, entry.first_) + setting_payload(entry.name_, entry.last_));
        for (std::size_t i = 0; i + 1 < wire.size(); ++i) {
            ASSERT_EQ(feed_wire(client, std::string_view(wire).substr(i, 1)), status::accepted);
        }
        EXPECT_EQ(feed_wire(client, std::string_view(wire).substr(wire.size() - 1)), status::protocol_failure);
        EXPECT_EQ(client.connection_error(), entry.error_);
        EXPECT_FALSE(client.peer_settings());
        const auto frames = take_frames(client);
        EXPECT_TRUE(has_frame(frames, ruvia::http2_frame_type::goaway, 0));
        EXPECT_FALSE(has_frame(frames, ruvia::http2_frame_type::settings, 0));
    }

    // The first violation wins, even if its replacement comes last.
    for (const bool window_first : {false, true}) {
        auto client = client_without_preface();
        const auto window = setting_payload(id::initial_window_size, 0x80000000U);
        const auto frame = setting_payload(id::max_frame_size, 16383);
        const auto repaired = setting_payload(id::max_frame_size, 16384) + setting_payload(id::initial_window_size, 65535);
        const auto wire = settings_frame((window_first ? window + frame : frame + window) + repaired);
        EXPECT_EQ(feed_wire(client, wire), status::protocol_failure);
        EXPECT_EQ(client.connection_error(), window_first ? error::flow_control_error : error::protocol_error);
        EXPECT_FALSE(client.peer_settings());
        EXPECT_FALSE(has_frame(take_frames(client), ruvia::http2_frame_type::settings, 0));
    }

    // The last entry restores the previous frame's value, but the
    // intermediate change is still processed (RFC 9113 §6.5.3).
    for (const auto name : {id::enable_connect_protocol, id::no_rfc7540_priorities}) {
        auto client = client_without_preface();
        const auto enabled = setting_payload(name, 1);
        ASSERT_EQ(feed_wire(client, settings_frame(enabled)), status::accepted);
        (void)take_frames(client);
        EXPECT_EQ(feed_wire(client, settings_frame(setting_payload(name, 0) + enabled)), status::protocol_failure);
        EXPECT_EQ(client.connection_error(), error::protocol_error);
        EXPECT_FALSE(has_frame(take_frames(client), ruvia::http2_frame_type::settings, 0));
    }

    // A valid intermediate value can still overflow an existing stream window.
    for (const auto increment : {1U, 2U}) {
        auto server = server_with_stream1_get();
        const auto updates = setting_payload(id::initial_window_size, 0x7ffffffeU) + setting_payload(id::initial_window_size, 100);
        const auto result = feed_wire(server, window_update_frame(1, increment) + settings_frame(updates));
        if (increment == 1) {
            ASSERT_EQ(result, status::accepted);
            ASSERT_TRUE(server.send_window_state(1));
            EXPECT_EQ(server.send_window_state(1)->stream_window_, 101);
        } else {
            EXPECT_EQ(result, status::protocol_failure);
            EXPECT_EQ(server.connection_error(), error::flow_control_error);
        }
    }
}

TEST(Ruvia, http2_receive_frame_metadata_settings_priority_fragments_and_rejection) {
    // 1. Metadata off produces no metadata events; on folds known SETTINGS duplicates & keeps unknown entries.
    for (const bool is_server : {true, false}) {
        std::string s_pay;
        append_setting(s_pay, 0xfefe, 0xabcdef01);
        append_setting(s_pay, 3, 13);
        append_setting(s_pay, 3, 7);
        append_setting(s_pay, 0xfefe, 0);
        auto wire = (is_server ? client_preface(s_pay) : settings_frame(s_pay)) + make_frame(ruvia::http2_frame_type::priority, 0, 7, priority_payload(0, 16, false)) + window_update_frame(0, 5);
        if (is_server) {
            append_frame(wire, ruvia::http2_frame_type::headers, flag_priority | flag_end_headers, 1, priority_payload(0, 32, true) + request_block("GET", "/metadata"));
        }
        auto off = is_server ? ruvia::http2_connection::server() : ruvia::http2_connection::client();
        ASSERT_EQ(off.feed(wire), ruvia::http2_feed_status::accepted);
        metadata_log off_log;
        off_log.drain(off);
        EXPECT_EQ(off_log.kinds_, is_server ? "R" : "");

        auto on = is_server ? ruvia::http2_connection::server({.receive_frame_metadata_ = true}) : ruvia::http2_connection::client({.receive_frame_metadata_ = true});
        auto swire = (is_server ? client_preface(s_pay) : settings_frame(s_pay)) + make_frame(ruvia::http2_frame_type::settings, flag_ack, 0) + make_frame(ruvia::http2_frame_type::settings, 0, 0);
        ASSERT_EQ(on.feed(swire), ruvia::http2_feed_status::accepted);
        swire.assign(swire.size(), '#');
        metadata_log on_log;
        on_log.drain(on);
        ASSERT_EQ(on_log.kinds_, "SS");
        ASSERT_EQ(on_log.settings_[0].size(), 3U);
        EXPECT_EQ(static_cast<std::uint16_t>(on_log.settings_[0][0].id_), 0xfefe);
        EXPECT_EQ(on_log.settings_[0][1].value_, 7U);
        EXPECT_TRUE(on_log.settings_[1].empty());
    }
    EXPECT_THROW((void)ruvia::http2_received_settings{}.at((std::numeric_limits<std::size_t>::max)()), std::out_of_range);

    // 2. Byte-by-byte framing publishes only on frame completion; padded+priority HEADERS precedes CONTINUATION.
    {
        auto server = ruvia::http2_connection::server({.receive_frame_metadata_ = true});
        metadata_log log;
        auto wire = client_preface();
        const auto s_end = wire.size();
        wire += window_update_frame(0, 5);
        const auto w1_end = wire.size();
        wire += window_update_frame(0, 11);
        for (std::size_t i = 0; i != wire.size(); ++i) {
            ASSERT_EQ(server.feed(std::string_view(wire).substr(i, 1)), ruvia::http2_feed_status::accepted);
            log.drain(server);
            EXPECT_EQ(log.kinds_.size(), static_cast<std::size_t>(i + 1 >= s_end) + static_cast<std::size_t>(i + 1 >= w1_end) + static_cast<std::size_t>(i + 1 == wire.size()));
        }
        EXPECT_EQ(log.kinds_, "SWW");
        EXPECT_EQ(log.windows_[0].second, 5U);
        EXPECT_EQ(log.windows_[1].second, 11U);
    }
    for (const bool cont : {false, true}) {
        auto server = ruvia::http2_connection::server({.receive_frame_metadata_ = true});
        metadata_log log;
        const auto block = request_block("GET", "/metadata");
        const auto split = cont ? block.size() / 2 : block.size();
        std::string pay(1, '\x03');
        pay += priority_payload(0, 256, true);
        pay.append(block.data(), split);
        pay.append(3, '\0');
        auto wire = client_preface() + window_update_frame(0, 3) + make_frame(ruvia::http2_frame_type::headers, cont ? 0x29 : 0x2d, 1, pay);
        if (cont) {
            ASSERT_EQ(server.feed(wire), ruvia::http2_feed_status::accepted);
            log.drain(server);
            EXPECT_EQ(log.kinds_, "SWP");
            EXPECT_TRUE(server.header_block_in_progress());
            wire = make_frame(ruvia::http2_frame_type::continuation, flag_end_headers, 1, std::string_view(block).substr(split));
        }
        wire += make_frame(ruvia::http2_frame_type::priority, 0, 5, priority_payload(0, 1, false)) + window_update_frame(0, 9);
        ASSERT_EQ(server.feed(wire), ruvia::http2_feed_status::accepted);
        log.drain(server);
        EXPECT_EQ(log.kinds_, "SWPRW");
        EXPECT_EQ(log.priorities_[0].weight_, 256U);
        EXPECT_TRUE(log.priorities_[0].exclusive_);
        EXPECT_EQ(log.windows_[1].second, 9U);
    }

    // 3. Applied WINDOW_UPDATE only; rejected frames publish no metadata.
    {
        auto server = ruvia::http2_connection::server({.receive_frame_metadata_ = true});
        metadata_log log;
        ASSERT_EQ(feed_wire(server, client_preface() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 3, request_block("GET", "/metadata"))), ruvia::http2_feed_status::accepted);
        log.drain(server);
        log = {};
        ASSERT_EQ(feed_wire(server, window_update_frame(1, 0) + window_update_frame(3, 17) + window_update_frame(0, 23)), ruvia::http2_feed_status::accepted);
        log.drain(server);
        ASSERT_EQ(log.kinds_, "WW");
        EXPECT_EQ(log.windows_[0], (std::pair<ruvia::http_stream_id, std::uint32_t>{3, 17}));
        EXPECT_EQ(log.windows_[1], (std::pair<ruvia::http_stream_id, std::uint32_t>{0, 23}));
        log = {};
        EXPECT_EQ(feed_wire(server, window_update_frame(3, 0)), ruvia::http2_feed_status::protocol_failure);
        log.drain(server);
        EXPECT_TRUE(log.kinds_.empty());
    }
    std::string bad_settings;
    append_setting(bad_settings, 3, 19);
    append_setting(bad_settings, 4, 0x80000000U);
    const std::string bad_pad = std::string(1, '\x08') + priority_payload(0, 1, false);
    auto short_prio = std::string(1, '\0') + priority_payload(0, 1, false);
    short_prio.pop_back();
    const std::array<std::pair<std::string, ruvia::http2_error_code>, 7> bad_cases{{
        {settings_frame(bad_settings) + make_frame(ruvia::http2_frame_type::priority, 0, 7, priority_payload(0, 1, false)), ruvia::http2_error_code::flow_control_error},
        {window_update_frame(0, 0), ruvia::http2_error_code::protocol_error},
        {make_frame(ruvia::http2_frame_type::priority, 0, 0, priority_payload(0, 16, false)), ruvia::http2_error_code::protocol_error},
        {make_frame(ruvia::http2_frame_type::priority, 0, 1, u32_bytes(0)), ruvia::http2_error_code::frame_size_error},
        {make_frame(ruvia::http2_frame_type::headers, 0x2d, 1, bad_pad), ruvia::http2_error_code::protocol_error},
        {make_frame(ruvia::http2_frame_type::headers, 0x2d, 1, short_prio), ruvia::http2_error_code::frame_size_error},
        {window_update_frame(0, 0x7fffffffU), ruvia::http2_error_code::flow_control_error},
    }};
    for (const auto& [tail, err] : bad_cases) {
        auto server = ruvia::http2_connection::server({.receive_frame_metadata_ = true});
        EXPECT_EQ(feed_wire(server, client_preface() + tail), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.connection_error(), err);
        metadata_log log;
        log.drain(server);
        EXPECT_EQ(log.kinds_, "S");
    }
}

TEST(Ruvia, http2_wire_observers_preserve_raw_frames_hpack_and_extensions) {
    // 1. Raw SETTINGS, priority, and fragmented HPACK across 1/7/4096-byte fragments.
    for (const std::size_t frag : {std::size_t{1}, std::size_t{7}, std::size_t{4096}}) {
        wire_observation_log obs;
        auto server = ruvia::http2_connection::server({.observers_ = {.frame_observer_ = &wire_observation_log::frame, .field_observer_ = &wire_observation_log::field, .context_ = &obs}});
        std::string settings;
        append_setting(settings, 3, 17);
        append_setting(settings, 0xfafa, 123);
        append_setting(settings, 3, 29);
        append_setting(settings, 1, 1024);
        append_setting(settings, 1, 4096);
        const std::string_view block("\x82\x86\x84\x41\x8c\xf1\xe3\xc2\xe5\xf2\x3a\x6b\xa0\xab\x90\xf4\xff", 17);
        const std::string hpay = std::string(1, '\x03') + priority_payload(3, 42, false) + std::string(block.substr(0, 6)) + std::string(3, '\0');
        const auto wire = client_preface(settings) + window_update_frame(0, 7340033) + make_frame(ruvia::http2_frame_type::priority, 0, 3, priority_payload(0, 256, true)) + make_frame(ruvia::http2_frame_type::headers, 0x29, 1, hpay) + make_frame(ruvia::http2_frame_type::continuation, flag_end_headers, 1, block.substr(6)) + make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 3, std::string_view("\xbe\x84\x87\x82", 4));
        for (std::size_t pos = 0; pos < wire.size(); pos += frag) {
            ASSERT_EQ(server.feed(std::string_view(wire).substr(pos, frag)), ruvia::http2_feed_status::accepted);
            drain_events(server);
        }
        ASSERT_EQ(obs.frames_.size(), 6U);
        EXPECT_EQ(obs.frames_[0].settings().size(), 5U);
        EXPECT_EQ(obs.frames_[1].window_increment_, 7340033U);
        EXPECT_EQ(obs.frames_[2].priority_->weight_, 256U);
        EXPECT_EQ(obs.frames_[3].priority_->stream_dependency_, 3U);
        EXPECT_EQ(obs.frames_[4].type_, ruvia::http2_frame_type::continuation);
        ASSERT_EQ(obs.fields_.size(), 8U);
        EXPECT_TRUE(obs.fields_[3].name_ == ":authority" && obs.fields_[3].value_ == "www.example.com" && obs.fields_[3].section_ == ruvia::http_field_section::header && obs.fields_[3].first_ == 3U && obs.fields_[3].frame_ == 4U);
        EXPECT_TRUE(obs.begins_ == 2U && obs.ends_ == 2U && !server.connection_error());
    }
    // 1b. Field observer classifies trailer sections separately from headers.
    {
        wire_observation_log obs;
        auto server = ruvia::http2_connection::server({.observers_ = {.field_observer_ = &wire_observation_log::field, .context_ = &obs}});
        const auto wire = client_preface() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers, 1, request_block("POST", "/t")) + make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 1, encode_headers({{"x-checksum", "abc"}}));
        ASSERT_EQ(feed_wire(server, wire), ruvia::http2_feed_status::accepted);
        drain_events(server);
        ASSERT_FALSE(obs.fields_.empty());
        EXPECT_EQ(obs.fields_.front().section_, ruvia::http_field_section::header);
        EXPECT_EQ(obs.fields_.back().section_, ruvia::http_field_section::trailer);
        EXPECT_EQ(obs.fields_.back().name_, "x-checksum");
    }

    // 2. Header observer sees extended CONNECT order even before semantic rejection.
    for (const bool malformed : {false, true}) {
        wire_observation_log obs;
        auto server = ruvia::http2_connection::server({.observers_ = {.field_observer_ = &wire_observation_log::field, .context_ = &obs}});
        auto block = encode_headers({{":protocol", "websocket"}, {":path", "/chat"}, {":scheme", "https"}, {":authority", "example.test:443"}, {":method", "CONNECT"}});
        if (malformed) {
            ruvia::test::hpack_encoder::encode_header(block, ":method", "CONNECT");
        }
        ruvia::test::hpack_encoder::encode_header(block, "sec-websocket-version", "13");
        ASSERT_EQ(feed_wire(server, client_preface() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers, 1, block)), ruvia::http2_feed_status::accepted);
        EXPECT_EQ(take_request_head(server).has_value(), !malformed);
        ASSERT_EQ(obs.fields_.size(), 6U);
        EXPECT_EQ(obs.fields_[0].name_, ":protocol");
        EXPECT_EQ(obs.fields_[5].name_, malformed ? ":method" : "sec-websocket-version");
        EXPECT_TRUE(obs.frames_.empty());
    }

    // 3. Unknown extensions, protocol rejection, and enabled ORIGIN/ALTSVC across 1-byte fragmentation.
    for (const bool is_server : {true, false}) {
        wire_observation_log obs;
        auto conn = is_server ? ruvia::http2_connection::server({.observers_ = {.frame_observer_ = &wire_observation_log::frame, .context_ = &obs}}) : ruvia::http2_connection::client({.observers_ = {.frame_observer_ = &wire_observation_log::frame, .context_ = &obs}});
        auto wire = (is_server ? client_preface() : settings_frame()) + make_frame(static_cast<ruvia::http2_frame_type>(0xee), 0, 0, "unknown") + make_frame(ruvia::http2_frame_type::origin, 0, 0, "not an origin list");
        if (is_server) {
            wire += make_frame(ruvia::http2_frame_type::alternative_service, 0, 0, "x");
        }
        wire += window_update_frame(0, 19);
        auto [st, log] = feed_and_log(conn, wire);
        EXPECT_EQ(st, ruvia::http2_feed_status::accepted);
        EXPECT_TRUE(log.origins_.empty() && log.altsvc_.empty());
        ASSERT_EQ(obs.frames_.size(), is_server ? 5U : 4U);
        EXPECT_EQ(obs.frames_.back().window_increment_, 19U);
    }
    {
        wire_observation_log obs;
        auto server = ruvia::http2_connection::server({.observers_ = {.frame_observer_ = &wire_observation_log::frame, .context_ = &obs}});
        EXPECT_EQ(feed_wire(server, client_preface() + window_update_frame(0, 0)), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::protocol_error);
        EXPECT_EQ(obs.frames_.size(), 2U);
    }
    const std::array<std::string_view, 1> origins{"https://example.test"};
    const auto origin_frame = require_http2(ruvia::encode_http2_origin_frame(origins));
    const auto altsvc_frame = require_http2(ruvia::encode_http2_alternative_service_frame(0, origins[0], "h3=\":443\""));
    auto adv_wire = settings_frame();
    const auto payload = ruvia::as_chars(origin_frame).substr(ruvia::http2_frame_header_bytes);
    append_frame(adv_wire, ruvia::http2_frame_type::origin, 0x08, 0, payload);
    append_frame(adv_wire, ruvia::http2_frame_type::origin, 0, 1, payload);
    append_frame(adv_wire, ruvia::http2_frame_type::origin, 0xf0, 0, payload);
    append_frame(adv_wire, static_cast<ruvia::http2_frame_type>(0xee), 0, 0, "discard me");
    adv_wire.append(ruvia::as_chars(altsvc_frame));
    append_frame(adv_wire, ruvia::http2_frame_type::origin, 0, 0, {});
    for (const bool observe : {false, true}) {
        for (const std::size_t frag : {std::size_t{1}, std::size_t{4096}}) {
            wire_observation_log obs;
            auto client = ruvia::http2_connection::client({.receive_origin_advertisements_ = true, .observers_ = {.frame_observer_ = observe ? &wire_observation_log::frame : nullptr, .context_ = &obs}});
            http2_event_log log;
            for (std::size_t pos = 0; pos < adv_wire.size(); pos += frag) {
                ASSERT_EQ(client.feed(std::string_view(adv_wire).substr(pos, frag)), ruvia::http2_feed_status::accepted);
                log.drain(client);
            }
            ASSERT_EQ(log.origins_.size(), 2U);
            ASSERT_EQ(log.origins_[0].origins_.size(), 1U);
            EXPECT_EQ(log.origins_[0].origins_[0], origins[0]);
            EXPECT_TRUE(log.origins_[1].origins_.empty());
            ASSERT_EQ(log.altsvc_.size(), 1U);
            EXPECT_EQ(log.altsvc_[0].field_value_, "h3=\":443\"");
            EXPECT_EQ(obs.frames_.size(), observe ? 7U : 0U);
        }
    }
}

TEST(Ruvia, http2_stream_alt_svc_ends_with_the_response_not_the_upload) {
    http2_pair peers;
    const auto id = peers.send_request({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()});
    ASSERT_TRUE(take_request_head(peers.server_));
    ASSERT_TRUE(peers.server_.submit_response_head(id, ruvia::http_response{}));
    peers.to_client();
    ASSERT_TRUE(drain_log(peers.client_).ended(id));

    EXPECT_EQ(peers.server_.submit_alternative_service_advertisement(id, {}, "clear"), ruvia::http_submit_status::invalid_state);
    ASSERT_EQ(peers.server_.submit_alternative_service_advertisement(0, "https://example.test", "clear"), ruvia::http_submit_status::accepted);
    peers.to_client();
    ASSERT_EQ(drain_log(peers.client_).altsvc_.size(), 1U);

    const auto late = make_frame(ruvia::http2_frame_type::alternative_service, 0, id, std::string_view("\0\0clear", 7));
    const auto result = feed_and_log(peers.client_, late);
    ASSERT_EQ(result.status_, ruvia::http2_feed_status::accepted);
    EXPECT_TRUE(result.log_.altsvc_.empty());
    ASSERT_EQ(result.log_.closes_.size(), 1U);
    EXPECT_EQ(result.log_.closes_.front().error(), ruvia::http2_error_code::stream_closed);
    EXPECT_EQ(ruvia::test::drain_output(peers.client_), rst_stream_frame(id, ruvia::http2_error_code::stream_closed));
}

TEST(Ruvia, http2_alternative_service_on_open_request_and_websocket_client_validation) {
    // 1. ALTSVC on connection & open stream survives peer graceful drain across 1-byte fragmentation.
    {
        http2_pair peers;
        constexpr std::string_view authority = "example.test:8443", origin = "https://example.test:8443";
        constexpr std::string_view field = "h2=\":8000\";\tma=60; persist=1, http%2F1.1=\"alt.example.test:8443\"; ext=\"a, b; c\\\"d\"";
        (void)peers.send_request({.authority_ = authority, .target_ = "/other"});
        ASSERT_TRUE(take_request_head(peers.server_).has_value());
        const auto sid = peers.send_request({.authority_ = authority, .target_ = "/selected"});
        ASSERT_EQ(take_request_head(peers.server_)->stream_id(), sid);

        ASSERT_EQ(peers.server_.submit_alternative_service_advertisement(0, origin, field), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.server_.submit_alternative_service_advertisement(0, origin, "clear"), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.server_.submit_alternative_service_advertisement(sid, {}, field), ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.server_.submit_streaming_response_head(sid, ruvia::http_response{}).has_value());
        ASSERT_EQ(peers.server_.submit_data(sid, "before", ruvia::http_stream_end::keep_open, 32).status_, ruvia::http_data_submit_status::complete);
        peers.to_client();
        const auto log = drain_log(peers.client_);
        ASSERT_EQ(log.sequence_, "AAAHD");
        EXPECT_EQ(log.altsvc_[0].field_value_, field);
        EXPECT_EQ(log.altsvc_[2].stream_id_, sid);
        EXPECT_EQ(log.text(sid), "before");

        ASSERT_EQ(peers.client_.begin_drain(), ruvia::http_submit_status::accepted);
        peers.to_server();
        ASSERT_TRUE(peers.server_.drain_final());
        ASSERT_EQ(peers.server_.submit_alternative_service_advertisement(sid, {}, "clear"), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.server_.submit_data(sid, "after", ruvia::http_stream_end::end_stream, 32).status_, ruvia::http_data_submit_status::complete);
        const auto wire = ruvia::test::drain_output(peers.server_);
        http2_event_log after;
        for (std::size_t i = 0; i < wire.size(); ++i) {
            ASSERT_EQ(peers.client_.feed(std::string_view(wire).substr(i, 1)), ruvia::http2_feed_status::accepted);
            after.drain(peers.client_);
        }
        EXPECT_EQ(after.sequence_, "GADDDDDE");
        EXPECT_EQ(after.altsvc_[0].field_value_, "clear");
        EXPECT_EQ(after.text(sid), "after");
    }
    // 2. WebSocket client ignores RFC 6455 key headers and rejects END_STREAM on response HEADERS.
    for (const auto& [name, value] : std::array<std::pair<std::string_view, std::string_view>, 2>{{{"sec-websocket-accept", "s3pPLMBiTxaQ9kYGzzhZRbK+xOo="}, {"sec-websocket-key", "dGhlIHNhbXBsZSBub25jZQ=="}}}) {
        auto client = websocket_client_connection();
        ruvia::websocket_client_negotiation neg({});
        const std::array headers{ruvia::http_header_view{"x-trace", "borrowed"}};
        const auto id = require_http2(client.submit_websocket_request_head(neg, "https", "example.test", "/ws", headers));
        const auto fed = feed_and_log(client, make_frame(ruvia::http2_frame_type::headers, flag_end_headers, id, status_block("200", {{name, value}})));
        EXPECT_TRUE(ruvia::validate_extended_connect_websocket_client_response(neg, fed.log_.responses_[0].head_, ruvia::http_stream_end::keep_open).has_value());
    }
    for (const bool end_on_headers : {false, true}) {
        auto client = websocket_client_connection();
        ruvia::websocket_client_negotiation neg({});
        const auto id = require_http2(client.submit_websocket_request_head(neg, "https", "example.test", "/ws"));
        auto wire = make_frame(ruvia::http2_frame_type::headers, end_on_headers ? flag_end_headers | flag_end_stream : flag_end_headers, id, status_block("200"));
        if (!end_on_headers) {
            append_frame(wire, ruvia::http2_frame_type::data, flag_end_stream, id, std::string_view("\x88\x05\x03\xe8"
                                                                                                    "bye",
                                                                                       7));
        }
        const auto fed = feed_and_log(client, wire);
        EXPECT_EQ(fed.log_.responses_[0].stream_ended_, end_on_headers);
        const auto res = ruvia::validate_extended_connect_websocket_client_response(neg, fed.log_.responses_[0].head_, end_on_headers ? ruvia::http_stream_end::end_stream : ruvia::http_stream_end::keep_open);
        if (end_on_headers) {
            ASSERT_FALSE(res);
            EXPECT_EQ(res.error(), ruvia::websocket_client_handshake_error::stream_closed);
        } else {
            EXPECT_TRUE(res.has_value() && fed.log_.sequence_ == "HTX");
        }
    }
}

#endif  // defined(RUVIA_ENABLE_HTTP2)
