#if defined(RUVIA_ENABLE_HTTP2)

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "http2_fixture.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "support/http2_hpack_fixture.h"

namespace {

using namespace ruvia::test::http2;
using submission = tl::expected<ruvia::http_stream_id, ruvia::http_submit_status>;

[[nodiscard]] bool client_submits_field(std::string_view name, std::string_view value) {
    auto client = ruvia::http2_connection::client({});
    const std::array headers{ruvia::http_header_view{name, value}};
    return client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .target_ = "/", .headers_ = headers, .content_ = ruvia::http_request_content_plan::streaming()}).has_value();
}

[[nodiscard]] bool server_accepts_field(std::string_view name, std::string_view value) {
    auto server = server_without_preface();
    const auto fed = feed_and_log(server, opening_wire(1, request_block("GET", "/", {{name, value}}), true));
    return fed.status_ == ruvia::http2_feed_status::accepted && !fed.log_.requests_.empty();
}

[[nodiscard]] submission submit_field_request(ruvia::http2_connection& client, unsigned entry, std::span<const ruvia::http_header_view> fields, ruvia::http_request_field_source source) {
    switch (entry) {
        case 0:
            return client.submit_request_head({.authority_ = "example.test", .headers_ = fields, .field_source_ = source});
        case 1:
            return client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .headers_ = fields, .content_ = ruvia::http_request_content_plan::streaming(), .field_source_ = source});
        case 2:
            return client.submit_request_head({.method_ = "CONNECT", .authority_ = "example.test:443", .headers_ = fields, .field_source_ = source});
        default:
            return client.submit_request_head({.method_ = "CONNECT", .protocol_ = "example", .authority_ = "example.test:443", .target_ = "/tunnel", .headers_ = fields, .field_source_ = source});
    }
}

}  // namespace

TEST(Ruvia, http2_public_server_request_snapshot_expectations_and_batched_content) {
    // 1. Release before message_end keeps terminal event.
    {
        auto server = server_without_preface();
        ASSERT_EQ(feed_wire(server, server_request_wire({})), ruvia::http2_feed_status::accepted);
        auto req = server.next_event();
        ASSERT_TRUE(req && req->request_head());
        ASSERT_EQ(submit_buffered_response(server, 1, ruvia::http_response{}), ruvia::http_submit_status::accepted);
        req.reset();
        const auto end = server.next_event();
        ASSERT_TRUE(end && end->message_end() && end->message_end()->stream_id() == 1 && end->message_end()->trailers().empty());
    }
    // 2. Snapshot HTTP decisions and body_open across batched DATA.
    {
        const auto block = request_block("POST", "/upload", {{"content-length", "1"}, {"expect", "100-continue"}});
        auto server = server_without_preface();
        const auto f1 = feed_and_log(server, opening_wire(1, block, false));
        ASSERT_EQ(f1.log_.requests_.size(), 1U);
        EXPECT_EQ(f1.log_.requests_[0].snapshot().content_, ruvia::http_request_content_indication::will_follow);
        EXPECT_TRUE(f1.log_.requests_[0].snapshot().body_open_ && !f1.log_.requests_[0].snapshot().connect_pending_);
        EXPECT_EQ(f1.log_.requests_[0].expectation_plan(ruvia::http_unsupported_expectation_policy::reject), ruvia::http_server_expectation_plan::send_continue);

        const auto f2 = feed_and_log(server, make_frame(ruvia::http2_frame_type::headers, flag_end_headers, 3, block) + make_frame(ruvia::http2_frame_type::data, 0, 3, "x"));
        EXPECT_TRUE(f2.log_.requests_[0].snapshot().body_open_);
        EXPECT_EQ(f2.log_.requests_[0].snapshot().content_, ruvia::http_request_content_indication::no_content);
        EXPECT_EQ(f2.log_.requests_[0].expectation_plan(ruvia::http_unsupported_expectation_policy::reject), ruvia::http_server_expectation_plan::no_action);
        EXPECT_EQ(f2.log_.text(3), "x");

        for (const bool fin_on_headers : {false, true}) {
            auto s = server_without_preface();
            auto w = opening_wire(1, request_block("POST", "/upload"), fin_on_headers);
            if (!fin_on_headers) {
                append_frame(w, ruvia::http2_frame_type::data, flag_end_stream, 1, "x");
            }
            const auto fed = feed_and_log(s, w);
            EXPECT_EQ(fed.log_.requests_[0].snapshot().body_open_, !fin_on_headers);
            EXPECT_EQ(fed.log_.requests_[0].snapshot().initial_end_stream_, fin_on_headers);
            EXPECT_TRUE(fed.log_.ended(1) && fed.log_.text(1) == (fin_on_headers ? "" : "x"));
        }
    }
    // 3. Semantically invalid expectations preserve upload boundaries and following stream 3.
    for (const std::string_view exp : {"bad field", "100-continue;foo=bar", "100-continue, bad field"}) {
        auto server = ruvia::http2_connection::server({});
        auto wire = client_preface();
        append_header_section(wire, 1, request_block("POST", "/upload", {{"content-length", "3"}, {"expect", exp}}), false, true);
        const auto f1 = feed_and_log(server, wire);
        ASSERT_EQ(f1.log_.sequence_, "R");
        const auto& req = f1.log_.requests_[0];
        EXPECT_EQ(req.expectation_plan(ruvia::http_unsupported_expectation_policy::reject), ruvia::http_server_expectation_plan::reject_unsupported);
        EXPECT_EQ(req.expectation_plan(ruvia::http_unsupported_expectation_policy::ignore), exp == "100-continue, bad field" ? ruvia::http_server_expectation_plan::send_continue : ruvia::http_server_expectation_plan::no_action);
        const auto body = feed_and_log(server, make_frame(ruvia::http2_frame_type::data, 0, 1, "a") + make_frame(ruvia::http2_frame_type::data, flag_end_stream, 1, "bc"));
        EXPECT_TRUE(body.log_.text(1) == "abc" && body.log_.ended(1));
        ASSERT_EQ(submit_buffered_response(server, 1, ruvia::http_response{}), ruvia::http_submit_status::accepted);
        std::string next_wire;
        append_header_section(next_wire, 3, request_block("GET", "/next"), true, true);
        EXPECT_EQ(feed_and_log(server, next_wire).log_.sequence_, "RE");
        EXPECT_FALSE(server.connection_error());
    }
}

TEST(Ruvia, http2_interleaved_uploads_large_frame_and_empty_end_gating) {
    // 1. Interleaved uploads keep wire order and gate feed with events_pending.
    {
        auto client = ruvia::http2_connection::client(), server = ruvia::http2_connection::server();
        const ruvia::http_request_head_view upload{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()};
        const auto first = client.submit_request_head(upload);
        ASSERT_TRUE(first);
        const auto s1 = *first;
        ASSERT_EQ(client.submit_data(s1, "a").consumed_bytes_, 1U);
        const auto second = client.submit_request_head(upload);
        ASSERT_TRUE(second);
        const auto s2 = *second;
        ASSERT_EQ(client.submit_data(s2, "b", ruvia::http_stream_end::end_stream).consumed_bytes_, 1U);
        ASSERT_EQ(client.submit_data(s1, "c").consumed_bytes_, 1U);
        const auto first_wire = ruvia::test::drain_output(client);
        ASSERT_EQ(feed_wire(server, first_wire), ruvia::http2_feed_status::accepted);

        std::optional<ruvia::http_received_data_credit> c1, c2;
        const auto head1 = server.next_event();
        ASSERT_TRUE(head1 && head1->request_head());
        ASSERT_EQ(head1->request_head()->stream_id(), s1);
        take_upload_data(server, s1, "a", ruvia::http_stream_end::keep_open, c1);
        const auto head2 = server.next_event();
        ASSERT_TRUE(head2 && head2->request_head());
        ASSERT_EQ(head2->request_head()->stream_id(), s2);
        take_upload_data(server, s2, "b", ruvia::http_stream_end::end_stream, c2);

        ASSERT_EQ(client.submit_data(s1, "d", ruvia::http_stream_end::end_stream).consumed_bytes_, 1U);
        const auto tail = ruvia::test::drain_output(client);
        EXPECT_EQ(server.feed(tail), ruvia::http2_feed_status::events_pending);
        take_upload_data(server, s1, "c", ruvia::http_stream_end::keep_open, c1);
        ASSERT_EQ(server.feed(tail), ruvia::http2_feed_status::accepted);
        take_upload_data(server, s1, "d", ruvia::http_stream_end::end_stream, c1);
        EXPECT_FALSE(server.next_event());
    }
    // 2. 65536-byte DATA frame on max 31-bit stream ID 0x7fffffff.
    {
        constexpr std::uint32_t frame_size = 65536;
        constexpr ruvia::http_stream_id id = 0x7fffffffU;
        auto server = ruvia::http2_connection::server({.settings_ = {.initial_window_size_ = frame_size, .max_frame_size_ = frame_size}});
        (void)ruvia::test::drain_output(server);
        const std::string payload(frame_size, 'x');
        const auto large_wire = client_preface() + make_frame(ruvia::http2_frame_type::settings, flag_ack, 0) + make_frame(ruvia::http2_frame_type::headers, flag_end_headers, id, request_block("POST", "/")) + make_frame(ruvia::http2_frame_type::data, flag_end_stream, id, payload);
        ASSERT_EQ(feed_wire(server, large_wire), ruvia::http2_feed_status::accepted);
        const auto head = server.next_event();
        ASSERT_TRUE(head && head->request_head());
        EXPECT_EQ(head->request_head()->stream_id(), id);
        std::optional<ruvia::http_received_data_credit> credit;
        take_upload_data(server, id, payload, ruvia::http_stream_end::end_stream, credit);
    }
    // 3. Consecutive empty ends preserve order around trailers and gate the next feed.
    {
        auto client = ruvia::http2_connection::client(), server = ruvia::http2_connection::server();
        const ruvia::http_request_head_view upload{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()};
        std::array<ruvia::http_stream_id, 4> ids{};
        for (auto& id : ids) {
            const auto submitted = client.submit_request_head(upload);
            ASSERT_TRUE(submitted);
            id = *submitted;
        }
        ASSERT_EQ(feed_and_log(server, ruvia::test::drain_output(client)).log_.requests_.size(), 4U);
        ASSERT_EQ(client.finish_stream(ids[2]), ruvia::http_finish_status::accepted);
        ASSERT_EQ(client.finish_stream(ids[0]), ruvia::http_finish_status::accepted);
        ASSERT_EQ(client.finish_request(ids[1], {{"x-end", "kept"}}), ruvia::http_finish_status::accepted);
        ASSERT_EQ(client.finish_stream(ids[3]), ruvia::http_finish_status::accepted);
        const auto finish_wire = ruvia::test::drain_output(client);
        ASSERT_EQ(feed_wire(server, finish_wire), ruvia::http2_feed_status::accepted);
        ASSERT_TRUE(client.submit_request_head(upload).has_value());
        const auto next = ruvia::test::drain_output(client);
        for (const auto id : {ids[2], ids[0], ids[1], ids[3]}) {
            EXPECT_EQ(server.feed(next), ruvia::http2_feed_status::events_pending);
            const auto ev = server.next_event();
            ASSERT_TRUE(ev && ev->message_end() && ev->message_end()->stream_id() == id);
            EXPECT_EQ(ev->message_end()->trailers().size(), id == ids[1] ? 1U : 0U);
        }
        ASSERT_EQ(server.feed(next), ruvia::http2_feed_status::accepted);
        const auto head = server.next_event();
        EXPECT_TRUE(head && head->request_head());
    }
}

TEST(Ruvia, http2_public_reset_and_lease_retention_preserve_events_and_settings) {
    // 1. Client reset before draining keeps response head + message_end readable.
    {
        auto client = ruvia::http2_connection::client({});
        ASSERT_TRUE(client.submit_request_head({.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/", .content_ = ruvia::http_request_content_plan::streaming()}).has_value());
        ASSERT_EQ(feed_wire(client, client_response_wire({}, false, true)), ruvia::http2_feed_status::accepted);
        ASSERT_EQ(client.submit_reset(1, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        const auto log = drain_log(client);
        ASSERT_TRUE(log.responses_.size() == 1U && log.responses_[0].head_.status() == ruvia::http_status::ok && log.ends_.size() == 1U);
    }
    // 2. Request + RST_STREAM(CANCEL) (single or split) keeps request_head + stream_closed.
    for (const bool split : {false, true}) {
        auto server = server_without_preface();
        auto wire = server_request_wire({});
        if (split) {
            ASSERT_EQ(server.feed(std::string_view(wire).substr(0, wire.size() - 1)), ruvia::http2_feed_status::accepted);
            wire.erase(0, wire.size() - 1);
        }
        const auto fed = feed_and_log(server, wire + rst_stream_frame(1, ruvia::http2_error_code::cancel));
        EXPECT_TRUE(fed.status_ == ruvia::http2_feed_status::accepted && !server.connection_error() && fed.log_.requests_.size() == 1U && fed.log_.closes_.size() == 1U);
    }
    // 3. Closed request lease does not overflow SETTINGS initial_window_size update.
    {
        auto server = server_without_preface();
        const auto first = feed_and_log(server, server_request_wire({}));
        ASSERT_EQ(first.log_.requests_.size(), 1U);
        ASSERT_EQ(feed_wire(server, window_update_frame(1, 0x7fff0000U)), ruvia::http2_feed_status::accepted);
        ASSERT_EQ(submit_buffered_response(server, 1, ruvia::http_response{}), ruvia::http_submit_status::accepted);
        drain_events(server);
        (void)ruvia::test::drain_output(server);
        ASSERT_EQ(feed_wire(server, settings_frame(setting_payload(ruvia::http2_setting_id::initial_window_size, 65536))), ruvia::http2_feed_status::accepted);
        EXPECT_FALSE(server.connection_error());
    }
}

TEST(Ruvia, http2_public_streaming_known_length_and_repeated_push_leases) {
    // 1. Streaming known-length upload (0 & 3) stays open for trailers and rejects short/forbidden trailers.
    for (const std::uint64_t length : {0U, 3U}) {
        http2_pair peers;
        const auto id = peers.send_request({.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming(length)});
        const auto hlog = drain_log(peers.server_);
        EXPECT_EQ(request_header(hlog.requests_[0], "content-length"), length == 0 ? "0" : "3");
        EXPECT_FALSE(hlog.ended(id));
        const std::array<ruvia::http_header_view, 1> trailers{{{"x-end", "retained"}}}, forbidden{{{"content-length", "3"}}};
        if (length != 0) {
            EXPECT_EQ(peers.client_.finish_request(id, trailers), ruvia::http_finish_status::invalid_message);
            EXPECT_EQ(peers.client_.submit_data(id, "abc", ruvia::http_stream_end::keep_open, 65535).status_, ruvia::http_data_submit_status::complete);
        }
        EXPECT_EQ(peers.client_.finish_request(id, forbidden), ruvia::http_finish_status::invalid_message);
        ASSERT_EQ(peers.client_.finish_request(id, trailers), ruvia::http_finish_status::accepted);
        peers.to_server();
        EXPECT_EQ(drain_log(peers.server_).ends_[0].trailers_[0].value(), "retained");
    }
    // 2. Repeated push request leases preserve fields and release streams across 100 rounds.
    {
        http2_pair peers({.enable_push_ = true});
        const auto parent_id = peers.send_request();
        const auto parent = take_request_head(peers.server_);
        ASSERT_TRUE(parent.has_value());
        const std::array<ruvia::http_header_view, 3> headers{{{"host", "EXAMPLE.test:443"}, {"cookie", "a=1"}, {"x-push", "request"}}};
        for (unsigned repeat = 0; repeat != 100; ++repeat) {
            const auto pushed = peers.server_.submit_push_request(parent_id, {.authority_ = "example.test", .target_ = "/asset?version=1", .headers_ = headers});
            ASSERT_TRUE(pushed.has_value());
            const auto req = pushed->build_request();
            EXPECT_TRUE(req.path() == "/asset" && req.raw_query() == "version=1" && req.header("cookie") == "a=1" && req.header("host") == "EXAMPLE.test:443");
            ASSERT_EQ(submit_buffered_response(peers.server_, pushed->stream_id(), ruvia::http_response{}), ruvia::http_submit_status::accepted);
            peers.to_client();
            const auto clog = drain_log(peers.client_);
            ASSERT_TRUE(clog.pushes_.size() == 1U && clog.ends_.size() == 1U);
            peers.to_server();
            drain_events(peers.server_);
        }
    }
}

TEST(Ruvia, http2_public_concurrency_limits_and_held_credit_capacity) {
    // 1. Server refuses stream beyond advertised SETTINGS_MAX_CONCURRENT_STREAMS = 128.
    {
        constexpr std::uint32_t limit = 128;
        auto server = server_without_preface();
        const auto block = request_block("GET", "/");
        auto wire = client_preface();
        for (std::uint32_t i = 0; i <= limit; ++i) {
            append_frame(wire, ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, i * 2 + 1, block);
        }
        const auto fed = feed_and_log(server, wire);
        EXPECT_TRUE(fed.log_.requests_.size() == limit && !server.connection_error());
        EXPECT_TRUE(ruvia::test::drain_output(server).ends_with(rst_stream_frame(limit * 2 + 1, ruvia::http2_error_code::refused_stream)));
    }
    // 2. available_request_streams reflects peer settings, resets, and drain without reserving.
    {
        EXPECT_EQ(ruvia::http2_connection::server({}).available_request_streams(4), 0U);
        auto client = ruvia::http2_connection::client({});
        EXPECT_EQ(client.available_request_streams(1000), 128U);
        EXPECT_EQ(client.available_request_streams(0), 0U);
        ASSERT_EQ(feed_and_log(client, settings_frame(setting_payload(ruvia::http2_setting_id::max_concurrent_streams, 2))).status_, ruvia::http2_feed_status::accepted);
        EXPECT_EQ(client.available_request_streams(4), 2U);
        const auto stream = client.submit_request_head({.authority_ = "example.test"});
        ASSERT_TRUE(stream);
        EXPECT_EQ(client.available_request_streams(4), 1U);
        ASSERT_EQ(client.submit_reset(*stream, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        EXPECT_EQ(client.available_request_streams(4), 2U);
        ASSERT_EQ(client.begin_drain(), ruvia::http_submit_status::accepted);
        EXPECT_EQ(client.available_request_streams(4), 0U);
        (void)ruvia::test::drain_output(client);
        EXPECT_EQ(client.submit_request_head({.authority_ = "example.test"}), submission(tl::unexpect, ruvia::http_submit_status::closed));
        EXPECT_TRUE(client.drained() && !client.wants_write());
    }
    // 3. Closed streams with held credit count toward local stream capacity and block drained().
    {
        http2_pair peers({.settings_ = {.max_concurrent_streams_ = 1}});
        const ruvia::http_request_head_view req{.authority_ = "example.test"};
        std::array<std::optional<ruvia::http_received_data_credit>, 4> credits;
        for (auto& credit : credits) {
            ASSERT_EQ(peers.client_.available_request_streams(1), 1U);
            const auto id = peers.send_request(req);
            drain_events(peers.server_);
            ruvia::http_response resp;
            resp.body("x");
            ASSERT_EQ(submit_buffered_response(peers.server_, id, resp), ruvia::http_submit_status::accepted);
            peers.to_client();
            auto clog = drain_log(peers.client_, /*hold_credit=*/true);
            ASSERT_TRUE(clog.held_credit_.has_value());
            credit.emplace(std::move(*clog.held_credit_));
        }
        EXPECT_EQ(peers.client_.submit_request_head(req), submission(tl::unexpect, ruvia::http_submit_status::local_stream_capacity_reached));
        credits.front().reset();
        const auto resumed = peers.client_.submit_request_head(req);
        ASSERT_TRUE(resumed);
        EXPECT_EQ(peers.client_.submit_reset(*resumed, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.client_.begin_drain(), ruvia::http_submit_status::accepted);
        EXPECT_FALSE(peers.client_.drained());
        for (auto& c : credits) {
            c.reset();
        }
        EXPECT_TRUE(peers.client_.drained());
    }
}

TEST(Ruvia, http2_upload_fin_does_not_release_capacity_before_response_end_headers) {
    auto client = client_without_preface();
    const auto settings = setting_payload(ruvia::http2_setting_id::max_concurrent_streams, 1) + setting_payload(ruvia::http2_setting_id::no_rfc7540_priorities, 1);
    ASSERT_EQ(feed_wire(client, settings_frame(settings)), ruvia::http2_feed_status::accepted);
    const auto submitted = client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()});
    ASSERT_TRUE(submitted);
    const auto id = *submitted;
    ASSERT_EQ(feed_wire(client, make_frame(ruvia::http2_frame_type::headers, flag_end_stream, id, status_block("200"))), ruvia::http2_feed_status::accepted);
    ASSERT_EQ(client.finish_request(id), ruvia::http_finish_status::accepted);
    (void)ruvia::test::drain_output(client);

    const ruvia::http_request_head_view next{.authority_ = "example.test"};
    EXPECT_EQ(client.available_request_streams(1), 0U);
    EXPECT_TRUE(rejected_with(client.submit_request_head(next), ruvia::http_submit_status::peer_stream_limit_reached));
    EXPECT_EQ(client.submit_priority_update(3, {}), ruvia::http_submit_status::peer_stream_limit_reached);
    EXPECT_FALSE(client.wants_write());

    const auto finished = feed_and_log(client, make_frame(ruvia::http2_frame_type::continuation, flag_end_headers, id, encode_headers({{"x-final", "ok"}})));
    ASSERT_EQ(finished.log_.sequence_, "HE");
    EXPECT_EQ(finished.log_.responses_.front().head_.header("x-final"), "ok");
    EXPECT_EQ(client.available_request_streams(1), 1U);
    ASSERT_EQ(client.submit_request_head(next), submission{3U});
    EXPECT_TRUE(has_frame(take_frames(client), ruvia::http2_frame_type::headers, 3));
}

TEST(Ruvia, http2_fragmented_trailers_signal_end_before_message_completion) {
    http2_pair peers;
    const auto id = peers.send_request({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()});
    drain_events(peers.server_);
    ASSERT_TRUE(peers.server_.submit_streaming_response_head(id, ruvia::http_response{}));
    peers.to_client();
    ASSERT_EQ(drain_log(peers.client_).sequence_, "H");

    // RFC 9113 §6.2: CONTINUATION belongs to HEADERS, including for trailers.
    const auto start = make_frame(ruvia::http2_frame_type::headers, flag_end_stream, id);
    const auto end = make_frame(ruvia::http2_frame_type::continuation, flag_end_headers, id, encode_headers({{"x-final", "ok"}}));
    for (auto* receiver : {&peers.client_, &peers.server_}) {
        ASSERT_EQ(receiver->feed(start), ruvia::http2_feed_status::accepted);
        EXPECT_EQ(receiver->stream_receive_status(id), ruvia::http2_stream_receive_status::ended);
        EXPECT_FALSE(receiver->next_event());
        if (receiver == &peers.client_) {
            EXPECT_EQ(receiver->submit_priority_update(id, {}), ruvia::http_submit_status::closed);
            EXPECT_FALSE(receiver->wants_write());
        }
        const auto finished = feed_and_log(*receiver, end);
        ASSERT_EQ(finished.log_.sequence_, "E");
        const auto& trailers = finished.log_.ends_.front().trailers_;
        ASSERT_EQ(trailers.size(), 1U);
        EXPECT_EQ(trailers[0].value(), "ok");
    }
}

TEST(Ruvia, http2_public_lowered_peer_stream_limit_and_goaway_do_not_reopen) {
    // 1. Lowering peer max_concurrent_streams 2 -> 1 preserves open/half-closed streams; raising to 2 reopens.
    {
        http2_pair peers({}, {.settings_ = {.max_concurrent_streams_ = 2}});
        const ruvia::http_request_head_view req{.authority_ = "example.test"};
        ASSERT_EQ(peers.client_.submit_request_head(req), submission{1U});
        ASSERT_EQ(peers.client_.submit_request_head({.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming()}), submission{3U});
        peers.to_server();
        ASSERT_EQ(drain_log(peers.server_).sequence_, "RER");

        ASSERT_EQ(peers.server_.submit_max_concurrent_streams(1), ruvia::http_submit_status::accepted);
        peers.to_client();
        peers.to_server();
        EXPECT_EQ(peers.client_.submit_request_head(req), submission(tl::unexpect, ruvia::http_submit_status::peer_stream_limit_reached));
        for (const ruvia::http_stream_id id : {1U, 3U}) {
            ASSERT_EQ(submit_buffered_response(peers.server_, id, ruvia::http_response{}), ruvia::http_submit_status::accepted);
            peers.to_client();
            ASSERT_EQ(drain_log(peers.client_).sequence_, "HE");
            EXPECT_EQ(peers.client_.submit_request_head(req), submission(tl::unexpect, ruvia::http_submit_status::peer_stream_limit_reached));
        }
        ASSERT_EQ(peers.server_.submit_max_concurrent_streams(2), ruvia::http_submit_status::accepted);
        peers.to_client();
        ASSERT_EQ(peers.client_.submit_request_head(req), submission{5U});
        ASSERT_EQ(peers.client_.submit_data(3U, "x", ruvia::http_stream_end::end_stream, 1).status_, ruvia::http_data_submit_status::complete);
        peers.to_server();
        EXPECT_EQ(drain_log(peers.server_).text(3U), "x");
        EXPECT_EQ(peers.client_.available_request_streams(2), 1U);
    }
    // 2. Raising peer limit from 0 after GOAWAY does not reopen submissions.
    {
        http2_pair peers({}, {.settings_ = {.max_concurrent_streams_ = 2}});
        const ruvia::http_request_head_view req{.authority_ = "example.test"};
        ASSERT_EQ(peers.send_request(req), 1U);
        drain_events(peers.server_);
        ASSERT_EQ(peers.client_.submit_request_head(req), submission{3U});
        const auto in_flight = ruvia::test::drain_output(peers.client_);

        ASSERT_EQ(peers.server_.submit_max_concurrent_streams(0), ruvia::http_submit_status::accepted);
        peers.to_client();
        EXPECT_EQ(peers.client_.submit_request_head(req), submission(tl::unexpect, ruvia::http_submit_status::peer_stream_limit_reached));
        ASSERT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
        peers.to_client();
        const auto glog = drain_log(peers.client_);
        ASSERT_TRUE(glog.sequence_ == "GU" && glog.goaways_[0].last_stream_id() == 1U && glog.unprocessed_[0] == 3U);

        ASSERT_EQ(peers.server_.submit_max_concurrent_streams(2), ruvia::http_submit_status::accepted);
        peers.to_client();
        EXPECT_EQ(peers.client_.available_request_streams(2), 0U);
        EXPECT_EQ(peers.client_.submit_request_head(req), submission(tl::unexpect, ruvia::http_submit_status::closed));

        ASSERT_EQ(peers.server_.feed(in_flight), ruvia::http2_feed_status::accepted);
        EXPECT_FALSE(peers.server_.next_event());
        peers.to_server();
        ASSERT_EQ(submit_buffered_response(peers.server_, 1U, ruvia::http_response{}), ruvia::http_submit_status::accepted);
        peers.to_client();
        drain_events(peers.client_);
        EXPECT_TRUE(peers.client_.drained() && !peers.client_.connection_error());
    }
}

TEST(Ruvia, http2_public_request_fields_te_forwarding_and_capacity) {
    // 1. Generated framing/expectation/metadata rejected; TE accepts only trailers (or empty lists on receive).
    for (const auto& [name, val] : std::array<std::pair<std::string_view, std::string_view>, 6>{{{"expect", "100-continue"}, {"content-length", "3"}, {"origin", "https://app.example/path"}, {"access-control-request-method", "POST GET"}, {"trailer", "Content-Length"}, {"te", "gzip"}}}) {
        EXPECT_FALSE(client_submits_field(name, val)) << name;
    }
    EXPECT_TRUE(client_submits_field("origin", "https://app.example") && server_accepts_field("origin", "https://app.example"));
    for (const std::string_view v : {"trailers", "TRAILERS", "trailers , trailers"}) {
        EXPECT_TRUE(client_submits_field("te", v) && server_accepts_field("te", v));
    }
    for (const std::string_view v : {"gzip", "trailers, gzip", "trailers;q=1"}) {
        EXPECT_FALSE(server_accepts_field("te", v));
    }
    for (const std::string_view v : {"", ",,", ", trailers,,"}) {
        auto server = server_without_preface();
        const auto fed = feed_and_log(server, opening_wire(1, request_block("GET", "/", {{"te", v}, {"x-after", "kept"}}), true));
        EXPECT_TRUE(fed.log_.sequence_ == "RE" && request_header(fed.log_.requests_[0], "te") == v && request_header(fed.log_.requests_[0], "x-after") == "kept");
    }

    // 2. Normalized request capacity accepts 80 fields with Host synthesis and Cookie joining.
    for (const std::size_t fields : {std::size_t{63}, std::size_t{80}}) {
        for (const bool explicit_host : {false, true}) {
            auto block = request_block("GET", "/capacity?x=kept");
            if (explicit_host) {
                ruvia::test::hpack_encoder::encode_header(block, "host", "EXAMPLE.test:443");
            }
            ruvia::test::hpack_encoder::encode_header(block, "cookie", "a=1");
            ruvia::test::hpack_encoder::encode_header(block, "cookie", "b=2");
            for (std::size_t i = static_cast<std::size_t>(explicit_host) + 2; i < fields; ++i) {
                ruvia::test::hpack_encoder::encode_header(block, "x-pad", "value");
            }
            auto wire = client_preface();
            append_header_section(wire, 1, block, true, true);
            append_header_section(wire, 3, request_block("GET", "/next"), true, false);
            auto server = ruvia::http2_connection::server({});
            const auto fed = feed_and_log(server, wire);
            ASSERT_TRUE(fed.log_.requests_.size() == 2U && fed.log_.ends_.size() == 2U && !server.connection_error());
            const auto req1 = fed.log_.requests_[0].build_request();
            EXPECT_EQ(req1.headers().size(), fields - 1 + static_cast<std::size_t>(!explicit_host));
            EXPECT_EQ(req1.header("Host"), explicit_host ? "EXAMPLE.test:443" : "example.test");
            EXPECT_EQ(req1.header("Cookie"), "a=1; b=2");
        }
    }

    // 3. Forwarded opaque values pass through HPACK across all 4 entry forms; hop-by-hop & duplicates stay rejected.
    for (const auto& field : std::to_array<ruvia::http_header_view>({{"content-type", "not-a-media-type"}, {"origin", "https://example.test/path"}, {"content-encoding", ", gzip,, br,"}, {"if-range", "\"unpaired\""}})) {
        for (unsigned entry = 0; entry != 4; ++entry) {
            http2_pair peers;
            EXPECT_FALSE(submit_field_request(peers.client_, entry, std::span{&field, 1}, ruvia::http_request_field_source::generated).has_value());
            ASSERT_EQ(submit_field_request(peers.client_, entry, std::span{&field, 1}, ruvia::http_request_field_source::forwarded), submission{1U});
            peers.to_server();
            EXPECT_EQ(request_header(drain_log(peers.server_).requests_[0], field.name()), field.value());
        }
    }
    for (unsigned entry = 0; entry != 4; ++entry) {
        http2_pair peers;
        for (const auto& bad : std::to_array<ruvia::http_header_view>({{"host", "other.test"}, {"content-length", "0"}, {"connection", "upgrade"}, {"te", ",trailers,"}, {"content-encoding", ",bad coding,"}})) {
            EXPECT_EQ(submit_field_request(peers.client_, entry, std::span{&bad, 1}, ruvia::http_request_field_source::forwarded), submission(tl::unexpect, ruvia::http_submit_status::invalid_message));
        }
        const auto dup = std::to_array<ruvia::http_header_view>({{"content-type", "invalid"}, {"content-type", "invalid"}});
        EXPECT_EQ(submit_field_request(peers.client_, entry, dup, ruvia::http_request_field_source::forwarded), submission(tl::unexpect, ruvia::http_submit_status::invalid_message));
        EXPECT_EQ(submit_field_request(peers.client_, entry, {}, static_cast<ruvia::http_request_field_source>(0xff)), submission(tl::unexpect, ruvia::http_submit_status::invalid_message));
    }
}

TEST(Ruvia, http2_public_options_trace_known_empty_and_opaque_metadata) {
    for (const auto& field : std::to_array<ruvia::http_header_view>({{"Authorization", "Basic YQ=="}, {"proxy-authorization", "Bearer token"}, {"Cookie", "sid=1"}})) {
        http2_pair peers;
        ruvia::http_request_head_view trace{.method_ = "TRACE", .authority_ = "example.test", .headers_ = std::span{&field, 1}};
        EXPECT_EQ(peers.client_.submit_request_head(trace), submission(tl::unexpect, ruvia::http_submit_status::invalid_message));
        trace.field_source_ = ruvia::http_request_field_source::forwarded;
        ASSERT_EQ(peers.client_.submit_request_head(trace), submission{1U});
        peers.to_server();
        const auto received = drain_log(peers.server_);
        ASSERT_EQ(received.requests_.size(), 1U);
        EXPECT_EQ(request_header(received.requests_.front(), field.name()), field.value());
    }

    // 1. Forwarded OPTIONS body keeps missing Content-Type; TRACE with body rejected; TRACE/OPTIONS zero-length accepted.
    for (const auto content : {ruvia::http_request_content_plan::known_length(1), ruvia::http_request_content_plan::streaming(1), ruvia::http_request_content_plan::streaming()}) {
        http2_pair peers;
        ruvia::http_request_head_view req{.method_ = "OPTIONS", .authority_ = "example.test", .content_ = content};
        EXPECT_FALSE(peers.client_.submit_request_head(req).has_value());
        req.method_ = "TRACE";
        req.field_source_ = ruvia::http_request_field_source::forwarded;
        EXPECT_FALSE(peers.client_.submit_request_head(req).has_value());
        req.method_ = "OPTIONS";
        ASSERT_EQ(peers.client_.submit_request_head(req), submission{1U});
        ASSERT_EQ(peers.client_.submit_data(1U, "x", ruvia::http_stream_end::end_stream, 65535).status_, ruvia::http_data_submit_status::complete);
        peers.to_server();
        const auto out = drain_log(peers.server_);
        ASSERT_EQ(out.sequence_, "RDE");
        EXPECT_TRUE(!request_header(out.requests_[0], "content-type") && out.text(1) == "x");
    }
    for (const bool head_end : {false, true}) {
        auto wire = server_request_wire({}, "TRACE", {}, head_end);
        if (!head_end) {
            append_frame(wire, ruvia::http2_frame_type::data, flag_end_stream, 1, {});
        }
        auto server = ruvia::http2_connection::server({});
        const auto fed = feed_and_log(server, wire);
        EXPECT_TRUE(fed.log_.sequence_ == "RE" && request_header(fed.log_.requests_[0], "Content-Length") == "0");
    }
    {
        auto wire = client_preface();
        append_header_section(wire, 1, request_block("OPTIONS", "*", {{"content-length", "3"}}), false, true);
        append_frame(wire, ruvia::http2_frame_type::data, flag_end_stream, 1, "abc");
        append_header_section(wire, 3, request_block("GET", "/next"), true, false);
        auto server = ruvia::http2_connection::server({});
        const auto fed = feed_and_log(server, wire);
        ASSERT_EQ(fed.log_.requests_.size(), 2U);
        const auto options_req = fed.log_.requests_[0].build_request();
        EXPECT_TRUE(options_req.path() == "*" && fed.log_.text(1) == "abc" && fed.log_.requests_[1].stream_id() == 3U);
    }

    // 2. Known empty requests never wait for 100-continue or send content.
    for (const std::string_view method : {"GET", "OPTIONS", "TRACE"}) {
        for (const bool streaming : {false, true}) {
            auto client = ruvia::http2_connection::client({});
            auto wire = ruvia::test::drain_output(client);
            ruvia::http_request_head_view head{.method_ = method, .authority_ = "example.test", .content_ = streaming ? ruvia::http_request_content_plan::streaming(0) : ruvia::http_request_content_plan::known_length(0), .expectation_ = ruvia::http_client_request_expectation::continue_};
            EXPECT_EQ(client.submit_request_head(head), submission(tl::unexpect, ruvia::http_submit_status::invalid_message));
            head.expectation_ = ruvia::http_client_request_expectation::none;
            ASSERT_EQ(client.submit_request_head(head), submission{1U});
            if (streaming) {
                EXPECT_EQ(client.submit_data(1, "x", ruvia::http_stream_end::keep_open, 65535).status_, ruvia::http_data_submit_status::invalid_message);
                EXPECT_EQ(client.submit_data(1, {}, ruvia::http_stream_end::end_stream, 65535).status_, ruvia::http_data_submit_status::complete);
            } else {
                EXPECT_THROW((void)client.submit_data(1, "x", ruvia::http_stream_end::keep_open, 65535), std::logic_error);
            }
            wire.append(ruvia::test::drain_output(client));
            auto server = ruvia::http2_connection::server({});
            const auto fed = feed_and_log(server, wire);
            ASSERT_EQ(fed.log_.sequence_, "RE");
            EXPECT_EQ(request_header(fed.log_.requests_[0], "Content-Length"), method == "TRACE" ? std::nullopt : std::optional<std::string>{"0"});
        }
    }

    // 3. Opaque metadata preserves request and response bodies in both roles.
    for (const bool server_role : {true, false}) {
        for (const std::string_view field : {"content-type", "origin", "trailer"}) {
            auto block = server_role ? request_block("POST", "/") : status_block("200");
            ruvia::test::hpack_encoder::encode_header(block, field, "text/plain; charset=\"unfinished");
            ruvia::test::hpack_encoder::encode_header(block, "content-length", "3");
            auto wire = server_role ? client_preface() : settings_frame();
            append_header_section(wire, 1, block, false, true);
            append_frame(wire, ruvia::http2_frame_type::data, flag_end_stream, 1, "abc");
            auto conn = server_role ? ruvia::http2_connection::server({}) : ruvia::http2_connection::client({});
            if (!server_role) {
                ASSERT_TRUE(conn.submit_request_head({.authority_ = "example.test"}).has_value());
            }
            const auto fed = feed_and_log(conn, wire);
            EXPECT_EQ(fed.log_.sequence_, server_role ? "RDE" : "HDE");
            EXPECT_EQ(fed.log_.text(1), "abc");
        }
    }
}

TEST(Ruvia, http2_public_completed_response_preserves_upload_half_continuation_and_retry) {
    // 1. Completed response keeps upload send half open and retires credits cleanly across finish/reset.
    for (const bool reset : {false, true}) {
        auto client = ruvia::http2_connection::client({});
        const auto submitted = client.submit_request_head({.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming(3)});
        ASSERT_TRUE(submitted);
        const auto id = *submitted;
        auto fed = feed_and_log(client, client_response_wire("ok"), /*hold_credit=*/true);
        EXPECT_TRUE(fed.log_.text(id) == "ok" && fed.log_.ended(id));
        if (!reset) {
            fed.log_.held_credit_.reset();
        }
        EXPECT_EQ(client.submit_data(id, "abc", ruvia::http_stream_end::keep_open, 65535).status_, ruvia::http_data_submit_status::complete);
        EXPECT_TRUE(reset ? client.submit_reset(id, ruvia::http2_error_code::cancel) == ruvia::http_submit_status::accepted : client.finish_request(id) == ruvia::http_finish_status::accepted);
        fed.log_.held_credit_.reset();
        drain_events(client);
        EXPECT_FALSE(client.connection_error());
    }
    // 2. Upload FIN between response HEADERS and CONTINUATION preserves response.
    {
        auto client = ruvia::http2_connection::client();
        const auto submitted = client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming(0)});
        ASSERT_TRUE(submitted);
        const auto upload = *submitted;
        ASSERT_EQ(feed_wire(client, settings_frame() + make_frame(ruvia::http2_frame_type::headers, flag_end_stream, upload, status_block("200"))), ruvia::http2_feed_status::accepted);
        ASSERT_TRUE(client.header_block_in_progress() && !client.next_event());
        ASSERT_EQ(client.finish_request(upload), ruvia::http_finish_status::accepted);
        const auto sibling = client.submit_request_head({.authority_ = "example.test"});
        ASSERT_TRUE(sibling);
        const auto fed = feed_and_log(client, make_frame(ruvia::http2_frame_type::continuation, flag_end_headers, upload, encode_headers({{"x-test", "continued"}})));
        ASSERT_EQ(fed.log_.sequence_, "HE");
        EXPECT_TRUE(fed.log_.responses_[0].stream_id_ == upload && fed.log_.responses_[0].stream_ended_ && fed.log_.responses_[0].head_.header("x-test") == "continued");
        EXPECT_EQ(client.stream_receive_status(*sibling), ruvia::http2_stream_receive_status::open);
    }
    // 3. Completed response keeps unconsumed upload suffix retryable once window reopens.
    {
        auto client = ruvia::http2_connection::client({});
        const auto submitted = client.submit_request_head({.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::known_length(65536)});
        ASSERT_TRUE(submitted);
        const auto id = *submitted;
        const std::string payload(65536, 'b');
        const auto sub = client.submit_data(id, payload, ruvia::http_stream_end::end_stream, payload.size());
        EXPECT_TRUE(sub.status_ == ruvia::http_data_submit_status::backpressured && sub.consumed_bytes_ == 65535U);
        (void)ruvia::test::drain_output(client);
        EXPECT_TRUE(feed_and_log(client, client_response_wire({})).log_.ended(id));
        (void)ruvia::test::drain_output(client);
        ASSERT_EQ(feed_wire(client, window_update_frame(0, 1) + window_update_frame(id, 1)), ruvia::http2_feed_status::accepted);
        EXPECT_FALSE(client.wants_write());
        const auto retried = client.submit_data(id, std::string_view(payload).substr(65535), ruvia::http_stream_end::end_stream, 1);
        EXPECT_TRUE(retried.status_ == ruvia::http_data_submit_status::complete && retried.consumed_bytes_ == 1U);
        const auto out = ruvia::test::drain_output(client);
        const auto frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(out));
        ASSERT_TRUE(frame && frame->length_ == 1U && frame->stream_id_ == id && (frame->flags_ & flag_end_stream) != 0);
    }
}

#endif  // defined(RUVIA_ENABLE_HTTP2)
