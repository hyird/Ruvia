#if defined(RUVIA_ENABLE_HTTP2)

#include "ruvia/http2_connection.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "http2_fixture.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "support/http2_hpack_fixture.h"

namespace {

using namespace ruvia::test::http2;

template <typename head_type, typename body_type>
constexpr bool can_build_http2_request = requires(head_type&& head, body_type&& body) { std::forward<head_type>(head).build_request(std::forward<body_type>(body)); };

static_assert(can_build_http2_request<ruvia::http_stream_request_head_event&, std::string&> && can_build_http2_request<const ruvia::http_stream_request_head_event&, const std::string&>);
static_assert(can_build_http2_request<ruvia::http_stream_request_head_event&, std::string_view> && can_build_http2_request<ruvia::http_stream_request_head_event&, const char (&)[5]>);
static_assert(!can_build_http2_request<ruvia::http_stream_request_head_event&, std::string> && !can_build_http2_request<ruvia::http_stream_request_head_event&, const std::string>);
static_assert(!can_build_http2_request<ruvia::http_stream_request_head_event, std::string_view> && !can_build_http2_request<const ruvia::http_stream_request_head_event, std::string_view>);

constexpr std::size_t regular_get_pseudo_field_bytes(std::string_view authority) {
    return 4 * 32 + std::string_view(":methodGET:schemehttps:authority:path/").size() + authority.size();
}

std::string_view single_header_block(ruvia::borrowed_text wire) {
    const auto frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(wire.view()));
    if (!frame || frame->type_ != static_cast<std::uint8_t>(ruvia::http2_frame_type::headers) || (frame->flags_ & 0x2cU) != 0x4U || frame->length_ != wire.size() - ruvia::http2_frame_header_bytes) {
        throw std::logic_error("test expected one complete HTTP/2 header block");
    }
    return wire.view().substr(ruvia::http2_frame_header_bytes);
}

ruvia::http2_connection server_with_request(std::string_view method = "POST") {
    auto server = server_without_preface();
    EXPECT_EQ(feed_and_log(server, server_request_wire({}, method)).log_.sequence_, "RE");
    (void)ruvia::test::drain_output(server);
    return server;
}

}  // namespace

TEST(Ruvia, http2_public_request_submission_refused_stream_and_status_contracts) {
    // 1. Exclusive submit_request_head success/error outcomes.
    {
        auto client = ruvia::http2_connection::client();
        EXPECT_EQ(client.submit_request_head({.method_ = "", .authority_ = "example.test"}), tl::unexpected(ruvia::http_submit_status::invalid_message));
        EXPECT_EQ(client.submit_request_head({.method_ = "CONNECT", .protocol_ = "websocket", .authority_ = "example.test"}), tl::unexpected(ruvia::http_submit_status::peer_capability_unavailable));
        EXPECT_EQ(require_http2(client.submit_request_head({.authority_ = "example.test"})), 1U);
        EXPECT_EQ(require_http2(client.submit_request_head({.method_ = "CONNECT", .authority_ = "example.test:443"})), 3U);
        EXPECT_EQ(ruvia::http2_connection::server().submit_request_head({.authority_ = "example.test"}), tl::unexpected(ruvia::http_submit_status::invalid_state));
    }
    // 2. RFC 9113 §8.7: REFUSED_STREAM before response -> unprocessed; after response -> stream_closed.
    {
        auto c1 = prepared_client();
        const auto f1 = feed_and_log(c1, settings_frame() + rst_stream_frame(1, ruvia::http2_error_code::refused_stream));
        EXPECT_EQ(f1.log_.sequence_, "U");
        EXPECT_EQ(f1.log_.unprocessed_[0], 1U);
        EXPECT_TRUE(c1.submit_request_head({.authority_ = "example.test"}).has_value());

        auto c2 = prepared_client();
        const auto f2 = feed_and_log(c2, client_response_wire("", false, false) + rst_stream_frame(1, ruvia::http2_error_code::refused_stream));
        EXPECT_TRUE(f2.log_.unprocessed_.empty() && f2.log_.closes_.size() == 1U && f2.log_.closes_[0].error() == ruvia::http2_error_code::refused_stream);
    }
    // 3. Server head view, explicit reset, and client stream_receive_status transitions.
    {
        auto server = server_without_preface();
        EXPECT_FALSE(server.header_block_in_progress());
        ASSERT_EQ(feed_wire(server, server_request_wire({})), ruvia::http2_feed_status::accepted);
        auto ev = server.next_event();
        ASSERT_TRUE(ev && ev->request_head());
        EXPECT_EQ(ev->request_head()->request_view().path_, "/upload");
        EXPECT_EQ(server.send_window_state(1)->available_, 65535U);
        EXPECT_TRUE(!server.stream_aborted(1) && server.stream_aborted(3));
        EXPECT_FALSE(server.validate_websocket_handshake(1, ev->request_head()->build_request({})).has_value());
        ev.reset();
        (void)ruvia::test::drain_output(server);
        EXPECT_FALSE(server.wants_write());
        ASSERT_EQ(server.submit_reset(1, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        const auto frames = take_frames(server);
        ASSERT_EQ(frames.size(), 1U);
        EXPECT_TRUE(frames[0].is(ruvia::http2_frame_type::rst_stream) && frames[0].header_.stream_id_ == 1);

        auto client = ruvia::http2_connection::client({});
        ASSERT_TRUE(client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming()}).has_value());
        (void)ruvia::test::drain_output(client);
        EXPECT_EQ(client.stream_receive_status(1), ruvia::http2_stream_receive_status::open);
        EXPECT_EQ(client.stream_receive_status(3), ruvia::http2_stream_receive_status::closed);
        ASSERT_EQ(feed_and_log(client, client_response_wire({}, false, false)).status_, ruvia::http2_feed_status::accepted);
        EXPECT_EQ(client.stream_receive_status(1), ruvia::http2_stream_receive_status::open);
        ASSERT_EQ(feed_wire(client, make_frame(ruvia::http2_frame_type::data, flag_end_stream, 1)), ruvia::http2_feed_status::accepted);
        EXPECT_EQ(client.stream_receive_status(1), ruvia::http2_stream_receive_status::ended);
        EXPECT_EQ(client.finish_request(1), ruvia::http_finish_status::accepted);
        EXPECT_EQ(client.stream_receive_status(1), ruvia::http2_stream_receive_status::closed);
    }
}

TEST(Ruvia, http2_generated_host_precedes_regular_fields_without_reordering_forwarded_lines) {
    http2_pair peers;
    constexpr std::array fields{ruvia::http_header_view{"x-tag", "one"}, ruvia::http_header_view{"Host", "example.test"}, ruvia::http_header_view{"x-tag", "two"}};
    for (const auto source : {ruvia::http_request_field_source::generated, ruvia::http_request_field_source::forwarded}) {
        (void)peers.send_request({.authority_ = "example.test", .headers_ = fields, .field_source_ = source});
        const auto head = take_request_head(peers.server_);
        ASSERT_TRUE(head);
        const auto request = head->build_request();
        const auto host = source == ruvia::http_request_field_source::generated ? 0U : 1U;
        ASSERT_EQ(request.headers().size(), 3U);
        EXPECT_EQ(request.headers()[host].name(), "host");
        EXPECT_EQ(request.headers()[1U - host].value(), "one");
        EXPECT_EQ(request.headers()[2].value(), "two");
    }
}

TEST(Ruvia, http2_forwarded_connect_retains_materialized_host_and_explicit_port) {
    http2_pair incoming;
    (void)incoming.send_request({.method_ = "CONNECT", .authority_ = "proxy.test:443"});
    const auto head = take_request_head(incoming.server_);
    ASSERT_TRUE(head);
    const auto request = head->build_request();
    ASSERT_EQ(request.header("host"), "proxy.test:443");

    http2_pair outgoing;
    ruvia::http_request_head_view forwarded{.method_ = request.method(), .authority_ = "proxy.test:8443", .headers_ = request.headers(), .field_source_ = ruvia::http_request_field_source::forwarded};
    EXPECT_TRUE(rejected_with(outgoing.client_.submit_request_head(forwarded), ruvia::http_submit_status::invalid_message));
    forwarded.authority_ = request.authority();
    (void)outgoing.send_request(forwarded);
    const auto received = take_request_head(outgoing.server_);
    ASSERT_TRUE(received);
    EXPECT_TRUE(received->connect());
    EXPECT_EQ(received->authority(), "proxy.test:443");
    EXPECT_EQ(request_header(*received, "host"), "proxy.test:443");
}

TEST(Ruvia, http2_public_server_request_joins_cookies_and_preserves_order) {
    struct cookie_case final {
        std::array<std::string_view, 3> crumbs_;
        std::optional<std::string_view> expected_;
    };
    for (const auto& tc : std::array{cookie_case{{"", "", ""}, std::nullopt}, cookie_case{{"", "a=b", "c=d"}, "a=b; c=d"}, cookie_case{{"a=b", "", "c=d"}, "a=b; c=d"}, cookie_case{{"a=b", "c=d", ""}, "a=b; c=d"}}) {
        auto server = server_without_preface();
        auto block = request_block("GET", "/");
        for (const auto crumb : tc.crumbs_) {
            ruvia::test::hpack_encoder::encode_header(block, "cookie", crumb);
        }
        const auto fed = feed_and_log(server, opening_wire(1, block, true));
        ASSERT_EQ(fed.log_.requests_.size(), 1U);
        EXPECT_EQ(request_header(fed.log_.requests_[0], "cookie"), tc.expected_);
    }

    auto server = ruvia::http2_connection::server({});
    const std::string session = "session=" + std::string(256, 'x');
    const auto block = encode_headers({{":method", "GET"}, {":scheme", "https"}, {":path", "/items?q=1"}, {"x-tag", "before"}, {"cookie", "a=1"}, {"cookie", "b=2"}, {"host", "example.test"}, {"cookie", session}, {"x-tag", "after"}, {"cookie", "c=3"}});
    const auto fed = feed_and_log(server, opening_wire(1, block, true));
    ASSERT_EQ(fed.log_.requests_.size(), 1U);
    const auto req = fed.log_.requests_[0].build_request();
    EXPECT_EQ(req.authority(), "example.test");
    EXPECT_EQ(req.header("cookie"), "a=1; b=2; " + session + "; c=3");
    ASSERT_EQ(req.headers().size(), 4U);
    EXPECT_TRUE(req.headers()[0].value() == "before" && req.headers()[2].value() == "after");
}

TEST(Ruvia, http2_public_send_window_lifecycle_credit_reset_and_closed_updates) {
    // 1. Outstanding credit keeps stream ended until released; closed stream ignores WINDOW_UPDATE(0/256).
    {
        auto server = server_without_preface();
        auto [st, log] = feed_and_log(server, server_request_wire("x"), /*hold_credit=*/true);
        ASSERT_EQ(log.sequence_, "RDE");
        ASSERT_EQ(submit_buffered_response(server, 1, ruvia::http_response{}), ruvia::http_submit_status::accepted);
        EXPECT_EQ(server.stream_receive_status(1), ruvia::http2_stream_receive_status::ended);
        EXPECT_FALSE(server.send_window_state(1));
        ASSERT_TRUE(log.held_credit_ && log.held_credit_->valid());
        EXPECT_EQ(server.submit_data(1, "late").status_, ruvia::http_data_submit_status::closed);
        EXPECT_EQ(server.finish_stream(1), ruvia::http_finish_status::closed);
        EXPECT_TRUE(rejected_with(server.submit_response_head(1, ruvia::http_response{}), ruvia::http_response_head_error::closed));
        log.held_credit_.reset();
        EXPECT_EQ(server.stream_receive_status(1), ruvia::http2_stream_receive_status::closed);
        (void)ruvia::test::drain_output(server);

        const auto next = feed_and_log(server, window_update_frame(1, 0) + window_update_frame(1, 256) + make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 3, request_block("GET", "/next")));
        EXPECT_TRUE(next.status_ == ruvia::http2_feed_status::accepted && !server.connection_error() && !server.wants_write() && next.log_.requests_.size() == 1U && next.log_.requests_[0].stream_id() == 3U);
    }
    // 2. Reset streams with held credit drop send_window_state immediately; unconsumed half-closed streams keep it.
    for (const bool peer_reset : {false, true}) {
        auto server = ruvia::http2_connection::server({});
        auto [st, log] = feed_and_log(server, server_request_wire("x", "POST", {}, false), /*hold_credit=*/true);
        ASSERT_EQ(log.sequence_, "RD");
        ASSERT_EQ(feed_wire(server, settings_frame(setting_payload(ruvia::http2_setting_id::initial_window_size, 0))), ruvia::http2_feed_status::accepted);
        ASSERT_TRUE(server.submit_streaming_response_head(1, ruvia::http_response{}).has_value());
        EXPECT_EQ(server.submit_data(1, "blocked", ruvia::http_stream_end::keep_open, 7).status_, ruvia::http_data_submit_status::backpressured);
        if (peer_reset) {
            EXPECT_EQ(feed_and_log(server, rst_stream_frame(1, ruvia::http2_error_code::cancel)).log_.sequence_, "C");
        } else {
            ASSERT_EQ(server.submit_reset(1, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        }
        EXPECT_TRUE(log.held_credit_->valid() && !server.send_window_state(1) && server.stream_aborted(1));
        EXPECT_EQ(server.submit_data(1, "blocked", ruvia::http_stream_end::keep_open, 7).status_, ruvia::http_data_submit_status::closed);
        log.held_credit_.reset();
    }
    {
        auto server = server_with_request("GET");
        ASSERT_EQ(feed_wire(server, settings_frame(setting_payload(ruvia::http2_setting_id::initial_window_size, 0))), ruvia::http2_feed_status::accepted);
        ASSERT_TRUE(server.submit_streaming_response_head(1, ruvia::http_response{}).has_value());
        (void)ruvia::test::drain_output(server);
        EXPECT_EQ(server.submit_data(1, "body", ruvia::http_stream_end::end_stream, 4).status_, ruvia::http_data_submit_status::backpressured);
        EXPECT_EQ(server.send_window_state(1)->available_, 0U);
        ASSERT_EQ(feed_wire(server, window_update_frame(1, 4)), ruvia::http2_feed_status::accepted);
        EXPECT_EQ(server.send_window_state(1)->available_, 4U);
        EXPECT_EQ(server.submit_data(1, "body", ruvia::http_stream_end::end_stream, 4).status_, ruvia::http_data_submit_status::complete);
        EXPECT_FALSE(server.send_window_state(1));
        const auto f = take_frames(server);
        ASSERT_TRUE(f.size() == 1U && f[0].payload_ == "body" && (f[0].header_.flags_ & flag_end_stream) != 0);
    }
}

TEST(Ruvia, http2_late_reset_does_not_reopen_retired_stream_or_discard_serialized_end) {
    for (const bool head_only : {true, false}) {
        auto server = server_with_request(head_only ? "HEAD" : "GET");
        if (head_only) {
            ASSERT_EQ(submit_buffered_response(server, 1, ruvia::http_response{}), ruvia::http_submit_status::accepted);
        } else {
            ASSERT_TRUE(server.submit_streaming_response_head(1, ruvia::http_response{}));
            (void)ruvia::test::drain_output(server);
            ASSERT_EQ(server.submit_data(1, {}, ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
        }
        const auto reset = feed_and_log(server, rst_stream_frame(1, ruvia::http2_error_code::cancel));
        ASSERT_EQ(reset.status_, ruvia::http2_feed_status::accepted);
        EXPECT_TRUE(reset.log_.sequence_.empty());
        const auto frames = take_frames(server);
        ASSERT_EQ(frames.size(), 1U);
        EXPECT_TRUE(frames.front().is(head_only ? ruvia::http2_frame_type::headers : ruvia::http2_frame_type::data));
        EXPECT_EQ(frames.front().header_.stream_id_, 1U);
        EXPECT_NE(frames.front().header_.flags_ & flag_end_stream, 0);
    }
}

TEST(Ruvia, http2_public_server_streaming_response_commit_plan_and_finish_are_public) {
    auto server = server_with_request();
    const auto committed = server.submit_streaming_response_head(1, ruvia::http_response{}, ruvia::http_response_trailer_intent::present);
    ASSERT_TRUE(committed.has_value());
    EXPECT_TRUE(std::holds_alternative<ruvia::http_multiplexed_frames>(committed->framing()));
    EXPECT_EQ(committed->head_disposition(), ruvia::http_response_stream_head_disposition::body_open);
    EXPECT_TRUE(committed->trailers_available());
    EXPECT_TRUE(rejected_with(server.submit_streaming_response_head(1, ruvia::http_response{}), ruvia::http_response_head_error::invalid_state));
    (void)ruvia::test::drain_output(server);

    const std::array fields{ruvia::http_header_view{"x-final", "done"}};
    const auto trailers = ruvia::validate_http_response_trailers(fields);
    ASSERT_EQ(server.submit_data(1, "body", ruvia::http_stream_end::keep_open, 65535).status_, ruvia::http_data_submit_status::complete);
    ASSERT_EQ(server.finish_response(1, trailers), ruvia::http_finish_status::accepted);

    std::string batch;
    ASSERT_EQ(server.drain_output_batch(1, batch).status_, ruvia::http2_output_batch_status::drained);
    EXPECT_EQ(ruvia::parse_http2_frame_header(ruvia::as_bytes(batch))->type_, static_cast<std::uint8_t>(ruvia::http2_frame_type::data));
    batch.clear();
    ASSERT_EQ(server.drain_output_batch(1, batch).status_, ruvia::http2_output_batch_status::drained);
    const auto term = ruvia::parse_http2_frame_header(ruvia::as_bytes(batch));
    ASSERT_TRUE(term && term->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::headers) && (term->flags_ & flag_end_stream) != 0);
    EXPECT_EQ(server.finish_response(1, trailers), ruvia::http_finish_status::closed);
}

TEST(Ruvia, http2_discarded_field_block_still_reports_hpack_decoding_errors) {
    for (const bool fragmented : {false, true}) {
        auto server = server_without_preface();
        // The duplicate :method rejects just this request. Index zero in
        // the discarded suffix is a connection error (RFC 7541 §6.1).
        auto wire = opening_wire() + make_frame(ruvia::http2_frame_type::headers, flag_end_stream, 1, "\x82\x82");
        if (fragmented) {
            const auto rejected = feed_and_log(server, wire);
            ASSERT_EQ(rejected.status_, ruvia::http2_feed_status::accepted);
            EXPECT_TRUE(rejected.log_.requests_.empty());
            wire.clear();
        }
        append_frame(wire, ruvia::http2_frame_type::continuation, flag_end_headers, 1, "\x80");
        const auto failed = feed_and_log(server, wire);
        EXPECT_EQ(failed.status_, ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::compression_error);
        EXPECT_TRUE(failed.log_.requests_.empty());
    }
}

TEST(Ruvia, http2_public_hpack_table_sync_across_reset_and_table_size_changes) {
    // 1. Resetting a queued request preserves HPACK dynamic table for following request.
    {
        http2_pair peers;
        const std::array fields{ruvia::http_header_view{"x-repeated", "shared across request streams"}};
        const ruvia::http_request_head_view req{.authority_ = "example.test", .target_ = "/repeated", .headers_ = fields};
        const auto first = peers.client_.submit_request_head(req);
        ASSERT_TRUE(first);
        ASSERT_EQ(peers.client_.submit_reset(*first, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        const auto second = peers.client_.submit_request_head(req);
        ASSERT_TRUE(second);
        peers.to_server();
        const auto log = drain_log(peers.server_);
        const auto found = std::ranges::find_if(log.requests_, [&](const auto& r) {
            return r.stream_id() == *second;
        });
        ASSERT_NE(found, log.requests_.end());
        EXPECT_EQ(request_header(*found, "x-repeated"), "shared across request streams");
    }
    // 2. Outbound table size changes keep bounded decoder state across 4096 -> 0 -> 65536 -> 0 -> 4096.
    {
        http2_pair peers;
        ruvia::test::hpack_decoder decoder;
        unsigned gen = 0;
        for (const std::uint32_t cap : {4096U, 0U, 65536U, 0U, 4096U}) {
            ASSERT_EQ(feed_wire(peers.server_, settings_frame(setting_payload(ruvia::http2_setting_id::header_table_size, cap))), ruvia::http2_feed_status::accepted);
            (void)ruvia::test::drain_output(peers.server_);
            decoder.set_max_dynamic_table_size((std::min)(cap, std::uint32_t{4096}));
            for (unsigned round = 0; round != 3; ++round) {
                const auto id = peers.send_request({.authority_ = "example.test", .target_ = "/table"});
                ASSERT_EQ(drain_log(peers.server_).sequence_, "RE");
                const std::string val(2000, static_cast<char>('a' + gen++));
                ruvia::http_response resp;
                resp.header("x-first", val);
                resp.header("x-second", val);
                resp.header("Date", "Wed, 21 Oct 2015 07:28:00 GMT");
                ASSERT_EQ(submit_buffered_response(peers.server_, id, resp), ruvia::http_submit_status::accepted);
                unsigned matched = 0;
                const auto resp_wire = ruvia::test::drain_output(peers.server_);
                EXPECT_EQ(decoder.decode(single_header_block(resp_wire), [&](std::string_view n, std::string_view v) {
                    if (n == "x-first" || n == "x-second") {
                        EXPECT_EQ(v, val);
                        ++matched;
                    }
                    return true;
                }),
                    ruvia::test::hpack_decode_status::accepted);
                EXPECT_EQ(matched, 2U);
            }
        }
        EXPECT_FALSE(peers.server_.connection_error());
    }
}

TEST(Ruvia, http2_forwarding_preserves_never_index_for_arbitrary_fields) {
    http2_pair peers;
    ruvia::test::hpack_decoder decoder;
    constexpr std::array fields{ruvia::http_header_view{"X-Private", "opaque"}, ruvia::http_header_view{"Accept", "*/*"}};
    const auto id = peers.client_.submit_request_head({.authority_ = "example.test", .headers_ = fields, .field_source_ = ruvia::http_request_field_source::forwarded});
    ASSERT_TRUE(id);
    const auto wire = ruvia::test::drain_output(peers.client_);
    unsigned seen = 0;
    ASSERT_EQ(decoder.decode(single_header_block(wire), [&](std::string_view name, std::string_view, bool never_indexed) {
        EXPECT_TRUE(never_indexed) << name;
        ++seen;
        return true;
    }),
        ruvia::test::hpack_decode_status::accepted);
    EXPECT_EQ(seen, 6U);
    ASSERT_EQ(feed_and_log(peers.server_, wire).log_.sequence_, "RE");

    ruvia::http_response cached;
    constexpr std::array update{ruvia::http_header_view{"X-Private", "updated"}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(ruvia::editable_http_headers(cached), update));
    ASSERT_EQ(submit_buffered_response(peers.server_, *id, cached), ruvia::http_submit_status::accepted);
    const auto reply = ruvia::test::drain_output(peers.server_);
    ruvia::test::hpack_decoder response_decoder;
    bool protected_value = false;
    ASSERT_EQ(response_decoder.decode(single_header_block(reply), [&](std::string_view name, std::string_view value, bool never_indexed) {
        if (name == "x-private" && value == "updated") {
            protected_value = never_indexed;
        }
        return true;
    }),
        ruvia::test::hpack_decode_status::accepted);
    EXPECT_TRUE(protected_value);
}

TEST(Ruvia, http2_generated_request_preserves_never_index_on_individually_forwarded_lines) {
    http2_pair peers;
    constexpr std::array fields{ruvia::http_header_view{"X-Local", "new"}, ruvia::http_header_view::forward("X-Private", "opaque"), ruvia::http_header_view::forward("Host", "example.test")};
    ASSERT_TRUE(peers.client_.submit_request_head({.authority_ = "example.test", .headers_ = fields}));
    const auto wire = ruvia::test::drain_output(peers.client_);
    ruvia::test::hpack_decoder decoder;
    std::vector<std::string> regular;
    ASSERT_EQ(decoder.decode(single_header_block(wire), [&](std::string_view name, std::string_view, bool never_indexed) {
        if (!name.starts_with(':')) {
            regular.emplace_back(name);
            if (name != "x-local") {
                EXPECT_TRUE(never_indexed) << name;
            }
        }
        return true;
    }),
        ruvia::test::hpack_decode_status::accepted);
    EXPECT_EQ(regular, (std::vector<std::string>{"host", "x-local", "x-private"}));
}

TEST(Ruvia, http2_interim_forwarding_preserves_never_index_after_rejection) {
    http2_pair peers;
    const auto id = peers.send_request();
    drain_events(peers.server_);
    ruvia::response_headers fields;
    fields.forward("X-Private", "secret");
    fields.forward("Connection", "close");
    const ruvia::http_interim_response_head hints(ruvia::http_status::early_hints, fields);
    EXPECT_TRUE(rejected_with(peers.server_.submit_interim_response_head(id, hints), ruvia::http_response_head_error::invalid_message));
    EXPECT_FALSE(peers.server_.wants_write());

    fields.erase("connection");
    ASSERT_TRUE(peers.server_.submit_interim_response_head(id, hints));
    const auto wire = ruvia::test::drain_output(peers.server_);
    ruvia::test::hpack_decoder decoder;
    bool protected_value = false;
    ASSERT_EQ(decoder.decode(single_header_block(wire), [&](std::string_view name, std::string_view value, bool never_indexed) {
        if (name == "x-private" && value == "secret") {
            protected_value = never_indexed;
        }
        return true;
    }),
        ruvia::test::hpack_decode_status::accepted);
    EXPECT_TRUE(protected_value);
}

TEST(Ruvia, http2_public_connection_compression_keeps_credentials_never_indexed) {
    http2_pair peers;
    ruvia::test::hpack_decoder request_decoder;
    ruvia::test::hpack_decoder response_decoder;
    const std::array credentials{ruvia::http_header_view{"Authorization", "Bearer test-only"}, ruvia::http_header_view{"Proxy-Authorization", "Basic dGVzdC1vbmx5"}, ruvia::http_header_view{"Cookie", "test-only=value"}};
    constexpr std::array<std::string_view, 3> wire_names{"authorization", "proxy-authorization", "cookie"};
    for (unsigned round = 0; round != 2; ++round) {
        const auto submitted = peers.client_.submit_request_head({.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/private", .headers_ = credentials});
        ASSERT_TRUE(submitted.has_value());
        const auto request_wire = ruvia::test::drain_output(peers.client_);
        std::array<bool, 3> matched{};
        ASSERT_EQ(request_decoder.decode(single_header_block(request_wire), [&](std::string_view name, std::string_view value, bool never_indexed) {
            for (std::size_t i = 0; i < wire_names.size(); ++i) {
                if (name == wire_names[i] && value == credentials[i].value()) {
                    EXPECT_TRUE(never_indexed);
                    matched[i] = true;
                }
            }
            return true;
        }),
            ruvia::test::hpack_decode_status::accepted);
        EXPECT_TRUE(std::ranges::all_of(matched, std::identity{}));

        auto [rs, rlog] = feed_and_log(peers.server_, request_wire);
        ASSERT_EQ(rs, ruvia::http2_feed_status::accepted);
        ASSERT_EQ(rlog.sequence_, "RE");
        const auto decoded = rlog.requests_[0].build_request();
        for (const auto& field : credentials) {
            EXPECT_EQ(decoded.header(field.name()), field.value());
        }

        ruvia::http_response response;
        response.header("Set-Cookie", "test-only=value; Path=/");
        response.header("x-repeated", "shared response field");
        response.header("Date", "Wed, 21 Oct 2015 07:28:00 GMT");
        ASSERT_EQ(submit_buffered_response(peers.server_, *submitted, response), ruvia::http_submit_status::accepted);
        const auto response_wire = ruvia::test::drain_output(peers.server_);
        bool saw_set_cookie = false;
        ASSERT_EQ(response_decoder.decode(single_header_block(response_wire), [&](std::string_view name, std::string_view value, bool never_indexed) {
            if (name == "set-cookie" && value == "test-only=value; Path=/") {
                EXPECT_TRUE(never_indexed);
                saw_set_cookie = true;
            }
            return true;
        }),
            ruvia::test::hpack_decode_status::accepted);
        EXPECT_TRUE(saw_set_cookie);
        auto [cs, clog] = feed_and_log(peers.client_, response_wire);
        ASSERT_EQ(cs, ruvia::http2_feed_status::accepted);
        EXPECT_EQ(clog.sequence_, "HE");
    }
    EXPECT_FALSE(peers.client_.connection_error() || peers.server_.connection_error());
}

TEST(Ruvia, http2_public_retried_data_and_trailers_keep_hpack_state_across_window_reopen) {
    for (const auto value_size : {ruvia::http2_default_max_frame_size - 12, ruvia::http2_default_max_frame_size - 11}) {
        auto server = server_with_request("GET");
        ASSERT_EQ(feed_wire(server, settings_frame(setting_payload(ruvia::http2_setting_id::initial_window_size, 0))), ruvia::http2_feed_status::accepted);
        (void)ruvia::test::drain_output(server);

        ruvia::http_response resp;
        resp.header("Date", "Wed, 21 Oct 2015 07:28:00 GMT");
        ASSERT_TRUE(server.submit_streaming_response_head(1, std::move(resp), ruvia::http_response_trailer_intent::present).has_value());
        (void)ruvia::test::drain_output(server);
        EXPECT_EQ(server.submit_data(1, "z", ruvia::http_stream_end::keep_open, 1).status_, ruvia::http_data_submit_status::backpressured);

        std::string value(value_size, 't');
        const auto expected = value;
        const std::array fields{ruvia::http_header_view{"x-tail", value}};
        const auto trailers = ruvia::validate_http_response_trailers(fields);

        ASSERT_EQ(feed_wire(server, settings_frame(setting_payload(ruvia::http2_setting_id::header_table_size, 0))), ruvia::http2_feed_status::accepted);
        (void)ruvia::test::drain_output(server);
        ASSERT_EQ(feed_wire(server, window_update_frame(1, 1)), ruvia::http2_feed_status::accepted);
        ASSERT_EQ(server.submit_data(1, "z", ruvia::http_stream_end::keep_open, 1).status_, ruvia::http_data_submit_status::complete);
        ASSERT_EQ(server.finish_response(1, trailers), ruvia::http_finish_status::accepted);
        value.assign(value_size, 'x');

        std::string body, encoded;
        unsigned header_runs = 0;
        bool complete = false;
        for (const auto& f : take_frames(server)) {
            if (f.is(ruvia::http2_frame_type::data)) {
                EXPECT_EQ(header_runs, 0U);
                body += f.payload_;
            } else {
                EXPECT_FALSE(complete);
                header_runs += f.is(ruvia::http2_frame_type::headers);
                encoded += f.payload_;
                complete = (f.header_.flags_ & flag_end_headers) != 0;
            }
        }
        EXPECT_TRUE(body == "z" && header_runs == 1U && complete && encoded.starts_with('\x20'));
        ruvia::test::hpack_decoder decoder;
        decoder.set_max_dynamic_table_size(0);
        unsigned count = 0;
        EXPECT_EQ(decoder.decode(encoded, [&](std::string_view n, std::string_view v) {
            ++count;
            EXPECT_TRUE(n == "x-tail" && v == expected);
            return true;
        }),
            ruvia::test::hpack_decode_status::accepted);
        EXPECT_TRUE(count == 1U && !server.send_window_state(1));
    }
}

TEST(Ruvia, http2_trailers_across_head_streaming_interleaved_and_rejected_connect) {
    // 1. Streaming HEAD ends at headers without sending trailers.
    {
        http2_pair peers;
        constexpr std::array te{ruvia::http_header_view{"TE", "Trailers"}};
        const auto id = peers.send_request({.method_ = "HEAD", .authority_ = "example.test", .headers_ = te});
        ASSERT_EQ(request_header(drain_log(peers.server_).requests_[0], "te"), "Trailers");
        ruvia::http_response resp;
        resp.header("Content-Length", "3");
        resp.header("Trailer", "Content-Digest");
        const auto committed = peers.server_.submit_streaming_response_head(id, std::move(resp), ruvia::http_response_trailer_intent::present);
        ASSERT_TRUE(committed && committed->head_disposition() == ruvia::http_response_stream_head_disposition::message_ended);
        peers.to_client();
        const auto clog = drain_log(peers.client_);
        ASSERT_EQ(clog.sequence_, "HE");
        EXPECT_TRUE(clog.responses_[0].stream_ended_ && std::ranges::empty(header_field_values(clog.responses_[0].head_.headers(), "trailer")));
        EXPECT_EQ(clog.ends_[0].semantics_, ruvia::http_message_content_semantics::metadata_only);
    }
    // A rejected duplicate ETag must not end the stream or enqueue a trailer.
    {
        http2_pair peers;
        const auto id = peers.send_request();
        drain_events(peers.server_);
        ruvia::http_response response;
        response.header("ETag", "\"head\"");
        ASSERT_TRUE(peers.server_.submit_streaming_response_head(id, std::move(response)).has_value());
        peers.to_client();
        ASSERT_EQ(drain_log(peers.client_).sequence_, "H");
        constexpr std::array duplicate{ruvia::http_header_view{"eTaG", "\"tail\""}};
        EXPECT_EQ(peers.server_.finish_response(id, ruvia::validate_http_response_trailers(duplicate)), ruvia::http_finish_status::invalid_message);
        EXPECT_FALSE(peers.server_.wants_write());
        constexpr std::array replacement{ruvia::http_header_view{"X-Final", "ok"}};
        ASSERT_EQ(peers.server_.finish_response(id, ruvia::validate_http_response_trailers(replacement)), ruvia::http_finish_status::accepted);
        peers.to_client();
        const auto received = drain_log(peers.client_);
        ASSERT_EQ(received.sequence_, "E");
        ASSERT_EQ(received.ends_[0].trailers_.size(), 1U);
        EXPECT_EQ(received.ends_[0].trailers_.front().name(), "x-final");
    }
    {
        http2_pair peers;
        constexpr std::array head{ruvia::http_header_view{"ETag", "\"head\""}};
        const auto id = peers.send_request({.method_ = "POST", .authority_ = "example.test", .headers_ = head, .content_ = ruvia::http_request_content_plan::streaming()});
        drain_events(peers.server_);
        constexpr std::array duplicate{ruvia::http_header_view{"etag", "\"tail\""}};
        EXPECT_EQ(peers.client_.finish_request(id, duplicate), ruvia::http_finish_status::invalid_message);
        EXPECT_FALSE(peers.client_.wants_write());
        constexpr std::array replacement{ruvia::http_header_view{"X-Final", "ok"}};
        ASSERT_EQ(peers.client_.finish_request(id, replacement), ruvia::http_finish_status::accepted);
        peers.to_server();
        const auto received = drain_log(peers.server_);
        ASSERT_EQ(received.sequence_, "E");
        ASSERT_EQ(received.ends_[0].trailers_.size(), 1U);
        EXPECT_EQ(received.ends_[0].trailers_.front().name(), "x-final");
    }
    // 2. Bidirectional streaming trailers for both nonempty and zero-length messages.
    for (const std::string_view body : {"abc", ""}) {
        http2_pair peers;
        constexpr auto fields = std::to_array<ruvia::http_header_view>({{"Trailer", "Content-Digest, X-Trace"}, {"trailer", "X-Optional"}, {"TE", "TrAiLeRs,\ttrailers"}, {"Te", "TRAILERS"}});
        const auto id = peers.send_request({.method_ = "POST", .authority_ = "example.test", .headers_ = std::span(fields).first(body.empty() ? 2 : 4), .content_ = ruvia::http_request_content_plan::streaming(ruvia::http_content_length(body.size()))});
        ASSERT_EQ(drain_log(peers.server_).sequence_, "R");

        ruvia::http_response resp;
        resp.header("Content-Length", body.empty() ? "0" : "3");
        resp.header("Trailer", "Accept-Ranges, Content-Digest");
        resp.header("Trailer", "ETag", ruvia::http_response_header_mode::append);
        ASSERT_TRUE(peers.server_.submit_streaming_response_head(id, std::move(resp), ruvia::http_response_trailer_intent::present).has_value());
        peers.to_client();
        ASSERT_EQ(drain_log(peers.client_).sequence_, "H");
        if (!body.empty()) {
            ASSERT_EQ(peers.client_.submit_data(id, body, ruvia::http_stream_end::keep_open, body.size()).consumed_bytes_, body.size());
            ASSERT_EQ(peers.server_.submit_data(id, body, ruvia::http_stream_end::keep_open, body.size()).consumed_bytes_, body.size());
            peers.to_server();
            peers.to_client();
            EXPECT_TRUE(drain_log(peers.server_).text(id) == body && drain_log(peers.client_).text(id) == body);
        }
        const std::string_view digest = body.empty() ? "sha-256=:47DEQpj8HBSa+/TImW+5JCeuQeRkm5NMpJWZG3hSuFU=:" : "sha-256=:ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa0=:";
        const auto r_tr = std::to_array<ruvia::http_header_view>({{"Content-Digest", digest}, {"ETag", "\"v1\""}});
        const auto q_tr = std::to_array<ruvia::http_header_view>({{"Content-Digest", digest}, {"X-Trace", "ok"}});
        EXPECT_EQ(peers.server_.submit_data(id, "x").status_, ruvia::http_data_submit_status::invalid_message);
        ASSERT_EQ(peers.server_.finish_response(id, ruvia::validate_http_response_trailers(r_tr)), ruvia::http_finish_status::accepted);
        ASSERT_EQ(peers.client_.finish_request(id, q_tr), ruvia::http_finish_status::accepted);
        peers.to_server();
        peers.to_client();
        EXPECT_TRUE(std::ranges::equal(header_field_values(drain_log(peers.server_).ends_[0].trailers_, "content-digest"), std::array{digest}));
        EXPECT_TRUE(std::ranges::equal(header_field_values(drain_log(peers.client_).ends_[0].trailers_, "etag"), std::array<std::string_view, 1>{"\"v1\""}));
    }
    // 3. Interleaved sibling stream keeps trailers isolated to stream 1.
    {
        auto client = prepared_client();
        const auto sibling = require_http2(client.submit_request_head({.authority_ = "example.test", .target_ = "/next"}));
        (void)ruvia::test::drain_output(client);
        auto wire = settings_frame();
        append_header_section(wire, 1, status_block("200", {{"content-length", "3"}, {"trailer", "Content-Digest, ETag"}}), false, false);
        append_header_section(wire, sibling, status_block("200", {{"content-length", "4"}}), false, false);
        append_frame(wire, ruvia::http2_frame_type::data, 0, 1, "ab");
        append_frame(wire, ruvia::http2_frame_type::data, flag_end_stream, sibling, "next");
        append_frame(wire, ruvia::http2_frame_type::data, 0, 1, "c");
        const auto f1 = feed_and_log(client, wire);
        EXPECT_TRUE(f1.log_.sequence_ == "HHDDED" && f1.log_.text(1) == "abc" && f1.log_.text(sibling) == "next");
        wire.clear();
        append_header_section(wire, 1, encode_headers({{"etag", "\"v1\""}}), true, true);
        const auto f2 = feed_and_log(client, wire);
        EXPECT_TRUE(f2.log_.sequence_ == "E" && f2.log_.ends_[0].stream_id_ == 1U && std::ranges::equal(header_field_values(f2.log_.ends_[0].trailers_, "etag"), std::array<std::string_view, 1>{"\"v1\""}));
    }
    // 4. Rejected CONNECT carries streaming trailers.
    {
        http2_pair peers;
        constexpr std::array te{ruvia::http_header_view{"TE", "trailers"}};
        const auto id = peers.send_request({.method_ = "CONNECT", .authority_ = "example.test:443", .headers_ = te});
        drain_events(peers.server_);
        ruvia::http_response resp;
        resp.status(ruvia::http_status::forbidden);
        resp.header("Content-Length", "0");
        resp.header("Trailer", "ETag");
        ASSERT_TRUE(peers.server_.submit_streaming_response_head(id, std::move(resp), ruvia::http_response_trailer_intent::present).has_value());
        const std::array tr{ruvia::http_header_view{"ETag", "\"c\""}};
        ASSERT_EQ(peers.server_.finish_response(id, ruvia::validate_http_response_trailers(tr)), ruvia::http_finish_status::accepted);
        peers.to_client();
        const auto clog = drain_log(peers.client_);
        ASSERT_EQ(clog.sequence_, "HE");
        EXPECT_EQ(clog.responses_[0].head_.status(), ruvia::http_status::forbidden);
        EXPECT_TRUE(std::ranges::equal(header_field_values(clog.ends_[0].trailers_, "etag"), std::array<std::string_view, 1>{"\"c\""}));
    }
}

TEST(Ruvia, http2_rejects_misplaced_capsule_indications_and_caps_the_emitted_date) {
    http2_pair peers;
    const auto id = peers.send_request();
    drain_events(peers.server_);
    const std::array fields{ruvia::http_header_view{"capsule-protocol", "?1"}};
    EXPECT_TRUE(rejected_with(peers.server_.submit_interim_response_head(id, ruvia::http_interim_response_head(ruvia::http_status::early_hints, fields)), ruvia::http_response_head_error::invalid_message));
    ruvia::http_response response;
    response.status(ruvia::http_status::bad_request);
    response.header("Capsule-Protocol", "?0");
    EXPECT_TRUE(rejected_with(peers.server_.submit_response_head(id, response), ruvia::http_response_head_error::invalid_message));
    EXPECT_FALSE(peers.server_.wants_write());
    response.remove_header("Capsule-Protocol");
    response.header("last-modified", "Wed, 21 Oct 2015 07:28:00 GMT");
    ASSERT_TRUE(peers.server_.submit_response_head(id, response, std::time_t{0}));
    peers.to_client();
    const auto log = drain_log(peers.client_);
    ASSERT_EQ(log.sequence_, "HE");
    const auto& head = log.responses_.front().head_;
    EXPECT_EQ(head.status(), ruvia::http_status::bad_request);
    EXPECT_EQ(head.header("last-modified"), "Thu, 01 Jan 1970 00:00:00 GMT");
}

TEST(Ruvia, http2_public_response_head_plan_content_encoding_and_transfer_encoding) {
    // 1. Content-Encoding buffered framing + empty GET/HEAD framing.
    {
        constexpr std::string_view encoded("\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\x03\x03\x00\x00\x00\x00\x00\x00\x00\x00\x00", 20);
        http2_pair peers;
        const auto id = peers.send_request();
        ASSERT_TRUE(take_request_head(peers.server_).has_value());
        drain_events(peers.server_);
        ruvia::http_response resp;
        resp.body("old");
        resp.header("ETag", "\"v1\"");
        resp.replace_body_with_content_encoding(std::string(encoded), " \tgzip\t ");
        ASSERT_EQ(submit_buffered_response(peers.server_, id, resp), ruvia::http_submit_status::accepted);
        const auto fed = feed_and_log(peers.client_, ruvia::test::drain_output(peers.server_));
        ASSERT_EQ(fed.log_.sequence_, "HDE");
        EXPECT_EQ(fed.log_.responses_[0].head_.header("content-encoding"), "gzip");
        EXPECT_EQ(fed.log_.responses_[0].head_.header("content-length"), "20");
        EXPECT_EQ(fed.log_.text(id), encoded);

        for (const std::string_view m : {"GET", "HEAD"}) {
            http2_pair ep;
            const auto eid = ep.send_request({.method_ = m, .authority_ = "example.test"});
            drain_events(ep.server_);
            ruvia::http_response empty;
            ASSERT_TRUE(ep.server_.submit_response_head(eid, empty).has_value());
            const auto f = feed_and_log(ep.client_, ruvia::test::drain_output(ep.server_));
            EXPECT_TRUE(f.log_.sequence_ == "HE" && f.log_.responses_[0].head_.header("content-length") == "0");
        }
    }
    // 2. Retry uses the current representation and the method of the actual stream.
    {
        http2_pair peers;
        const auto id = peers.send_request();
        drain_events(peers.server_);
        ruvia::http_response denied;
        denied.status(ruvia::http_status::unauthorized);
        EXPECT_TRUE(rejected_with(peers.server_.submit_response_head(id, denied), ruvia::http_response_head_error::invalid_message));
        denied.header("WWW-Authenticate", "Bearer");
        ASSERT_TRUE(peers.server_.submit_response_head(id, denied).has_value());
        peers.to_client();
        const auto log = drain_log(peers.client_);
        ASSERT_EQ(log.sequence_, "HE");
        EXPECT_EQ(log.responses_[0].head_.header("www-authenticate"), "Bearer");
    }
    EXPECT_TRUE(rejected_with(ruvia::http2_connection::server({}).submit_response_head(1, {}), ruvia::http_response_head_error::closed));
    EXPECT_TRUE(rejected_with(prepared_client().submit_streaming_response_head(1, {}), ruvia::http_response_head_error::invalid_state));
    for (const std::string_view method : {"POST", "HEAD"}) {
        http2_pair peers;
        const auto id = peers.send_request({.method_ = method, .authority_ = "example.test"});
        drain_events(peers.server_);
        ruvia::http_response r;
        r.body("old");
        r.header("Connection", "close");
        EXPECT_TRUE(rejected_with(peers.server_.submit_response_head(id, r), ruvia::http_response_head_error::invalid_message));
        EXPECT_FALSE(peers.server_.wants_write());
        r.remove_header("Connection");
        ruvia::http_response range;
        range.status(ruvia::http_status::partial_content);
        range.header("Content-Range", "bytes 1-2/3");
        range.header("Content-Length", "2");
        EXPECT_TRUE(rejected_with(peers.server_.submit_streaming_response_head(id, std::move(range)), ruvia::http_response_head_error::invalid_message));
        EXPECT_FALSE(peers.server_.wants_write());
        r.body("payload");
        const auto plan = peers.server_.submit_response_head(id, r);
        ASSERT_TRUE(plan.has_value());
        EXPECT_EQ(plan->content_length(), 7U);
        ASSERT_EQ(plan->send_body(), method == "POST");
        if (plan->send_body()) {
            ASSERT_EQ(peers.server_.submit_data(id, r.body(), ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
        }
        peers.to_client();
        const auto log = drain_log(peers.client_);
        ASSERT_EQ(log.sequence_, method == "HEAD" ? "HE" : "HDE");
        EXPECT_EQ(log.responses_[0].head_.content_length(), 7U);
        EXPECT_EQ(log.responses_[0].stream_ended_, method == "HEAD");
        EXPECT_EQ(log.text(id), method == "HEAD" ? "" : "payload");
    }
    // 3. RFC 9113 §8.2.2: `chunked` Transfer-Encoding hint is stripped on H2; any other value is rejected.
    for (const auto status : {ruvia::http_status::ok, ruvia::http_status::no_content, ruvia::http_status::not_modified}) {
        for (const bool streaming : {false, true}) {
            http2_pair peers;
            const auto id = peers.send_request();
            drain_events(peers.server_);
            ruvia::http_response resp;
            resp.status(status);
            resp.header("Transfer-Encoding", "ChUnKeD");
            if (streaming) {
                const auto c = peers.server_.submit_streaming_response_head(id, std::move(resp));
                ASSERT_TRUE(c.has_value());
                if (c->head_disposition() == ruvia::http_response_stream_head_disposition::body_open) {
                    ASSERT_EQ(peers.server_.submit_data(id, {}, ruvia::http_stream_end::end_stream, 65535).status_, ruvia::http_data_submit_status::complete);
                }
            } else {
                ASSERT_TRUE(peers.server_.submit_response_head(id, resp).has_value());
            }
            const auto fed = feed_and_log(peers.client_, ruvia::test::drain_output(peers.server_));
            EXPECT_TRUE(fed.log_.sequence_ == "HE" && !fed.log_.responses_[0].head_.header("transfer-encoding"));
        }
    }
    for (const std::string_view bad : {"gzip", "gzip, chunked", "", "chunked, chunked"}) {
        for (const bool streaming : {false, true}) {
            auto server = server_with_request();
            ruvia::http_response resp;
            resp.header("Transfer-Encoding", bad);
            if (streaming) {
                EXPECT_TRUE(rejected_with(server.submit_streaming_response_head(1, std::move(resp)), ruvia::http_response_head_error::invalid_message));
            } else {
                EXPECT_TRUE(rejected_with(server.submit_response_head(1, resp), ruvia::http_response_head_error::invalid_message));
            }
        }
    }
}

TEST(Ruvia, http2_public_ownership_across_connection_destruction_and_move) {
    auto escaped_credit = [&] {
        auto client = prepared_client();
        return feed_and_log(client, client_response_wire("x"), /*hold_credit=*/true).log_.held_credit_;
    }();
    ASSERT_TRUE(escaped_credit && escaped_credit->valid());
    auto other = prepared_client();
    (void)ruvia::test::drain_output(other);
    escaped_credit.reset();
    EXPECT_FALSE(other.wants_write() || other.connection_error());

    auto server = server_without_preface();
    const auto req_wire = server_request_wire("x");
    ASSERT_EQ(feed_wire(server, req_wire), ruvia::http2_feed_status::accepted);
    auto req = server.next_event(), chunk = server.next_event();
    ASSERT_TRUE(req && req->request_head() && chunk && chunk->data());
    server = ruvia::http2_connection::server({});
    const std::string body = "x";
    const auto mat = req->request_head()->build_request(body);
    EXPECT_TRUE(mat.body().data() == body.data() && mat.method() == "POST" && mat.header("content-length") == "1");
    EXPECT_EQ(chunk->data()->text(), "x");
}

TEST(Ruvia, http2_public_header_list_budgets_and_field_count_limits) {
    // 1. Dynamic MAX_HEADER_LIST_SIZE settings changes preserve request progress.
    {
        http2_pair peers({.receive_frame_metadata_ = true});
        drain_events(peers.client_);
        constexpr auto exact = static_cast<std::uint32_t>(regular_get_pseudo_field_bytes("example.test"));
        ruvia::http_stream_id next = 1;
        for (const auto lim : {exact, 0U, exact}) {
            apply_peer_header_limit(peers.client_, lim);
            const auto ev = peers.client_.next_event();
            ASSERT_TRUE(ev && ev->received_settings() && ev->received_settings()->at(0).value_ == lim);
            if (lim == 0) {
                EXPECT_TRUE(rejected_with(peers.client_.submit_request_head({.authority_ = "example.test"}), ruvia::http_submit_status::invalid_message));
                EXPECT_FALSE(peers.client_.wants_write());
                continue;
            }
            const auto id = peers.send_request();
            EXPECT_EQ(id, next);
            next += 2;
            EXPECT_EQ(drain_log(peers.server_).sequence_, "RE");
            ruvia::http_response resp;
            resp.status(ruvia::http_status::no_content);
            ASSERT_EQ(submit_buffered_response(peers.server_, id, resp), ruvia::http_submit_status::accepted);
            peers.to_client();
            EXPECT_EQ(drain_log(peers.client_).sequence_, "HE");
        }
    }
    // 2. Enforce the smaller of local and peer limits, even without frame metadata.
    for (const auto limit : {std::size_t{256}, std::size_t{ruvia::max_http_header_bytes}}) {
        http2_pair peers;
        const auto advertised = static_cast<std::uint32_t>(limit == ruvia::max_http_header_bytes ? limit + 1 : limit);
        apply_peer_header_limit(peers.client_, advertised);
        apply_peer_header_limit(peers.server_, advertised);
        EXPECT_FALSE(peers.client_.next_event() || peers.server_.next_event());
        constexpr std::string_view auth = "example.test", name = "x-note", date = "Wed, 21 Oct 2015 07:28:00 GMT";
        const auto req_sz = limit - regular_get_pseudo_field_bytes(auth) - 32 - name.size();
        const auto int_sz = limit - 2 * 32 - std::string_view(":status103").size() - name.size();
        const auto fin_sz = limit - 3 * 32 - std::string_view(":status204date").size() - date.size() - name.size();
        const std::string text(int_sz + 1, 'a');
        const std::string_view sv = text;

        std::array f{ruvia::http_header_view{name, sv.substr(0, req_sz + 1)}};
        EXPECT_TRUE(rejected_with(peers.client_.submit_request_head({.authority_ = auth, .headers_ = f}), ruvia::http_submit_status::invalid_message));
        EXPECT_FALSE(peers.client_.wants_write());
        f[0] = {name, sv.substr(0, req_sz)};
        const auto id = peers.send_request({.authority_ = auth, .headers_ = f});
        EXPECT_EQ(id, 1U);
        EXPECT_EQ(request_header(drain_log(peers.server_).requests_[0], name), f[0].value());

        f[0] = {name, sv};
        EXPECT_TRUE(rejected_with(peers.server_.submit_interim_response_head(id, ruvia::http_interim_response_head(ruvia::http_status::early_hints, f)), ruvia::http_response_head_error::invalid_message));
        EXPECT_FALSE(peers.server_.wants_write());
        f[0] = {name, sv.substr(0, int_sz)};
        ASSERT_TRUE(peers.server_.submit_interim_response_head(id, ruvia::http_interim_response_head(ruvia::http_status::early_hints, f)).has_value());
        peers.to_client();
        EXPECT_EQ(drain_log(peers.client_).sequence_, "I");
        ruvia::http_response resp;
        resp.status(ruvia::http_status::no_content);
        resp.header("Date", date);
        resp.header(name, sv.substr(0, fin_sz + 1));
        EXPECT_TRUE(rejected_with(peers.server_.submit_response_head(id, resp), ruvia::http_response_head_error::invalid_message));
        EXPECT_FALSE(peers.server_.wants_write());
        resp.header(name, sv.substr(0, fin_sz));
        ASSERT_TRUE(peers.server_.submit_response_head(id, resp).has_value());
        peers.to_client();
        EXPECT_EQ(drain_log(peers.client_).sequence_, "HE");

        const auto tid = peers.send_request({.method_ = "POST", .authority_ = auth, .content_ = ruvia::http_request_content_plan::streaming()});
        drain_events(peers.server_);
        const auto tr_sz = limit - name.size() - 32;
        const std::string tr_val(tr_sz + 1, 'a');
        const std::array over{ruvia::http_header_view{name, tr_val}}, exact{ruvia::http_header_view{name, std::string_view(tr_val).substr(0, tr_sz)}};
        EXPECT_EQ(peers.client_.finish_request(tid, over), ruvia::http_finish_status::invalid_message);
        EXPECT_FALSE(peers.client_.wants_write());
        ASSERT_EQ(peers.client_.finish_request(tid, exact), ruvia::http_finish_status::accepted);
        peers.to_server();
        EXPECT_EQ(drain_log(peers.server_).ends_[0].trailers_.front().value(), exact[0].value());
        ruvia::http_response oversized;
        oversized.header(name, sv);
        EXPECT_TRUE(rejected_with(peers.server_.submit_streaming_response_head(tid, std::move(oversized)), ruvia::http_response_head_error::invalid_message));
        EXPECT_FALSE(peers.server_.wants_write());
        ASSERT_TRUE(peers.server_.submit_streaming_response_head(tid, ruvia::http_response{}, ruvia::http_response_trailer_intent::present).has_value());
        peers.to_client();
        EXPECT_EQ(drain_log(peers.client_).sequence_, "H");
        EXPECT_EQ(peers.server_.finish_response(tid, ruvia::validate_http_response_trailers(over)), ruvia::http_finish_status::invalid_message);
        EXPECT_FALSE(peers.server_.wants_write());
        ASSERT_EQ(peers.server_.finish_response(tid, ruvia::validate_http_response_trailers(exact)), ruvia::http_finish_status::accepted);
        peers.to_client();
        EXPECT_EQ(drain_log(peers.client_).ends_[0].trailers_.front().value(), exact[0].value());
    }
    // 3. Field-count limits for requests (with cookies/Host), responses (with Date/CL), and received trailers.
    {
        http2_pair peers;
        std::vector<ruvia::http_header_view> fields{{"cookie", "a=1"}, {"cookie", "b=2"}};
        fields.resize(fields.size() + ruvia::max_http_header_fields - 1, {"x-note", "value"});
        EXPECT_EQ(peers.client_.submit_request_head({.authority_ = "example.test", .headers_ = fields}), tl::unexpected(ruvia::http_submit_status::invalid_message));
        fields.pop_back();
        const auto id = peers.send_request({.authority_ = "example.test", .headers_ = fields});
        const auto req_log = drain_log(peers.server_);
        const auto received_req = req_log.requests_[0].build_request();
        EXPECT_EQ(received_req.headers().size(), ruvia::max_http_header_fields);

        std::array<ruvia::http_header_view, ruvia::max_http_header_fields + 1> hints;
        hints.fill({"link", "</style.css>; rel=preload; as=style"});
        EXPECT_TRUE(rejected_with(peers.server_.submit_interim_response_head(id, ruvia::http_interim_response_head(ruvia::http_status::early_hints, hints)), ruvia::http_response_head_error::invalid_message));
        ASSERT_TRUE(peers.server_.submit_interim_response_head(id, ruvia::http_interim_response_head(ruvia::http_status::early_hints, std::span(hints).first(ruvia::max_http_header_fields))).has_value());
        ruvia::http_response resp;
        resp.body("p");
        for (std::size_t i = 0; i < ruvia::max_http_header_fields - 2; ++i) {
            resp.header("X-Note", "value", ruvia::http_response_header_mode::append);
        }
        resp.header("X-Extra", "overflow");
        EXPECT_TRUE(rejected_with(peers.server_.submit_response_head(id, resp, std::time_t{1'700'000'000}), ruvia::http_response_head_error::invalid_message));
        resp.remove_header("X-Extra");
        ASSERT_TRUE(peers.server_.submit_response_head(id, resp, std::time_t{1'700'000'000}).has_value());
        ASSERT_EQ(peers.server_.submit_data(id, "p", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
        peers.to_client();
        const auto clog = drain_log(peers.client_);
        EXPECT_EQ(clog.responses_[0].head_.headers().size(), ruvia::max_http_header_fields);
    }
    for (const bool over : {false, true}) {
        const auto count = ruvia::max_http_header_fields + static_cast<std::size_t>(over);
        auto client = prepared_client();
        auto wire = settings_frame();
        append_header_section(wire, 1, status_block("200"), false, false);
        std::string tblock;
        for (std::size_t i = 0; i < count; ++i) {
            ruvia::test::hpack_encoder::encode_header(tblock, "server-timing", "db;dur=5");
        }
        append_header_section(wire, 1, tblock, true, false);
        const auto fed = feed_and_log(client, wire);
        EXPECT_EQ(fed.log_.ends_.size(), over ? 0U : 1U);
        EXPECT_EQ(fed.log_.closes_.size(), over ? 1U : 0U);
    }
}

TEST(Ruvia, http2_public_encoded_header_budget_and_undrained_control_limits) {
    // 1. Encoded header block budget across HEADERS, CONTINUATION, and PUSH_PROMISE.
    constexpr std::uint32_t limit = 64;
    constexpr std::size_t encoded_limit = 4 * limit;
    const auto block = status_block("299");
    for (const bool fragmented : {false, true}) {
        for (const std::size_t excess : {0U, 1U}) {
            auto client = ruvia::http2_connection::client({.settings_ = {.max_header_list_size_ = limit}});
            const auto s1 = client.submit_request_head({.authority_ = "example.test"});
            ASSERT_TRUE(s1);
            const auto pad = encoded_limit + excess - block.size() - 1;
            const auto first_len = fragmented ? block.size() - 1 : block.size();
            std::string pay(1, static_cast<char>(pad));
            pay.append(block, 0, first_len);
            pay.append(pad, '\0');
            auto wire = settings_frame();
            const auto off = wire.size();
            const auto add = [&](ruvia::http_stream_id id) {
                append_frame(wire, ruvia::http2_frame_type::headers, static_cast<std::uint8_t>(flag_end_stream | flag_padded | (fragmented ? 0 : flag_end_headers)), id, pay);
                if (fragmented) {
                    append_frame(wire, ruvia::http2_frame_type::continuation, flag_end_headers, id, std::string_view(block).substr(first_len));
                }
            };
            add(*s1);
            if (excess != 0) {
                EXPECT_EQ(client.feed(wire), ruvia::http2_feed_status::protocol_failure);
                EXPECT_EQ(client.connection_error(), ruvia::http2_error_code::compression_error);
            } else {
                const auto s2 = client.submit_request_head({.authority_ = "example.test"});
                ASSERT_TRUE(s2);
                add(*s2);
                ASSERT_EQ(client.feed(std::string_view(wire).substr(0, off + ruvia::http2_frame_header_bytes)), ruvia::http2_feed_status::accepted);
                EXPECT_TRUE(client.header_block_in_progress());
                const auto fed = feed_and_log(client, std::string_view(wire).substr(off + ruvia::http2_frame_header_bytes));
                ASSERT_EQ(fed.log_.sequence_, "HEHE");
                EXPECT_EQ(fed.log_.responses_[0].head_.status().value(), 299U);
            }
        }
    }
    {
        auto client = ruvia::http2_connection::client({.settings_ = {.max_header_list_size_ = limit}, .enable_push_ = true});
        const auto parent = client.submit_request_head({.authority_ = "example.test"});
        ASSERT_TRUE(parent);
        std::string pay("\0\0\0\0\2", 5);
        append_request_fields(pay, "GET", "/");
        const auto pad = encoded_limit + 1 - pay.size();
        pay.front() = static_cast<char>(pad);
        pay.append(pad, '\0');
        EXPECT_EQ(feed_wire(client, settings_frame() + make_frame(ruvia::http2_frame_type::push_promise, flag_padded | flag_end_headers, *parent, pay)), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(client.connection_error(), ruvia::http2_error_code::compression_error);
    }

    // 2. Undrained PING/SETTINGS ACK limit triggers ENHANCE_YOUR_CALM.
    for (const auto type : {ruvia::http2_frame_type::ping, ruvia::http2_frame_type::settings}) {
        auto client = ruvia::http2_connection::client({.settings_ = {.max_non_progress_frames_ = 4000}});
        ASSERT_EQ(feed_wire(client, settings_frame()), ruvia::http2_feed_status::accepted);
        (void)ruvia::test::drain_output(client);
        const std::string_view pay = type == ruvia::http2_frame_type::ping ? "12345678" : "";
        const auto frame = make_frame(type, 0, 0, pay);
        std::string expected;
        for (std::size_t i = 0; i < 1000; ++i) {
            ASSERT_EQ(client.feed(frame), ruvia::http2_feed_status::accepted);
            append_frame(expected, type, flag_ack, 0, pay);
        }
        EXPECT_EQ(ruvia::test::drain_output(client), expected);
        for (std::size_t i = 0; i < 1000; ++i) {
            ASSERT_EQ(client.feed(frame), ruvia::http2_feed_status::accepted);
        }
        EXPECT_EQ(client.feed(frame), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(client.connection_error(), ruvia::http2_error_code::enhance_your_calm);
    }
}

#endif  // defined(RUVIA_ENABLE_HTTP2)
