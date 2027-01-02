#if defined(RUVIA_ENABLE_HTTP2)

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "http2_fixture.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_header.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "support/http2_hpack_fixture.h"

namespace {

using namespace ruvia::test::http2;

}  // namespace

TEST(Ruvia, http2_push_head_empty_non_http_path_and_owned_metadata) {
    // 1. HEAD push preserves repeated fields, joined Cookie, and metadata_only end while parent stays open.
    {
        http2_pair peers({.enable_push_ = true});
        const auto parent_id = peers.send_request({.method_ = "POST", .scheme_ = "http", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()});
        ASSERT_TRUE(drain_log(peers.server_).requests_[0].snapshot().body_open_);
        const auto fields = std::to_array<ruvia::http_header_view>({{"Accept", "text/css"}, {"Cookie", "a=1"}, {"Accept", "text/plain;q=0.5"}, {"cookie", ""}, {"Host", "EXAMPLE.TEST"}, {"CoOkIe", "b=2"}, {"TE", "trailers, TRAILERS"}});
        const auto pushed = peers.server_.submit_push_request(parent_id, {.method_ = "HEAD", .scheme_ = "http", .authority_ = "example.test:80", .target_ = "/asset?version=1", .headers_ = fields});
        ASSERT_TRUE(pushed.has_value());
        const auto id = pushed->stream_id();
        const auto pushed_req = pushed->build_request();
        EXPECT_EQ(pushed_req.header("cookie"), "a=1; b=2");
        EXPECT_EQ(pushed_req.header("te"), "trailers");
        ASSERT_EQ(pushed_req.headers().size(), 5U);
        EXPECT_EQ(pushed_req.headers()[0].name(), "host");
        peers.to_client();
        const auto plog = drain_log(peers.client_);
        ASSERT_EQ(plog.sequence_, "P");
        const auto& p = plog.pushes_[0];
        EXPECT_TRUE(p.associated_stream_id_ == parent_id && p.promised_stream_id_ == id && p.request_.method_ == "HEAD");
        ASSERT_EQ(p.request_.headers_.size(), 5U);
        EXPECT_EQ(p.request_.headers_[0].name(), "host");
        EXPECT_EQ(p.request_.headers_[3].value(), "trailers");
        EXPECT_EQ(p.request_.headers_[4].value(), "a=1; b=2");

        ruvia::http_response repr;
        repr.body("body that a GET would send");
        const auto write = peers.server_.submit_response_head(id, repr);
        ASSERT_TRUE(write.has_value());
        EXPECT_FALSE(write->send_body());
        peers.to_client();
        const auto rlog = drain_log(peers.client_);
        ASSERT_EQ(rlog.sequence_, "HE");
        EXPECT_TRUE(rlog.responses_[0].stream_ended_ && rlog.responses_[0].head_.content_length() == repr.body().size() && rlog.ends_[0].semantics_ == ruvia::http_message_content_semantics::metadata_only);
        ASSERT_EQ(peers.client_.finish_request(parent_id), ruvia::http_finish_status::accepted);
        peers.to_server();
        EXPECT_EQ(drain_log(peers.server_).sequence_, "E");
    }
    // 2. Non-HTTP(S) scheme preserves empty :path.
    {
        http2_pair peers({.enable_push_ = true});
        const auto pid = peers.send_request({.scheme_ = "ftp", .authority_ = "example.test", .target_ = "/directory/"});
        drain_events(peers.server_);
        const auto pushed = peers.server_.submit_push_request(pid, {.scheme_ = "ftp", .authority_ = "example.test", .target_ = ""});
        ASSERT_TRUE(pushed.has_value());
        peers.to_client();
        const auto plog = drain_log(peers.client_);
        EXPECT_TRUE(plog.pushes_[0].request_.scheme_ == "ftp" && plog.pushes_[0].request_.target_.empty());
        ASSERT_EQ(submit_buffered_response(peers.server_, pushed->stream_id(), ruvia::http_response{}), ruvia::http_submit_status::accepted);
        peers.to_client();
        EXPECT_EQ(drain_log(peers.client_).sequence_, "HE");
    }
    // 3. Push metadata outlives wire & connection for single-frame and CONTINUATION-fragmented blocks.
    for (const std::size_t n : {std::size_t{1000}, std::size_t{20'000}}) {
        std::optional<ruvia::http2_event> promise;
        const std::string val(n, 'q');
        {
            http2_pair peers({.enable_push_ = true});
            const auto pid = peers.send_request();
            drain_events(peers.server_);
            const std::array f{ruvia::http_header_view{"x-owned", val}};
            ASSERT_TRUE(peers.server_.submit_push_request(pid, {.authority_ = "example.test", .target_ = "/owned", .headers_ = f}).has_value());
            auto wire = ruvia::test::drain_output(peers.server_);
            EXPECT_EQ((ruvia::parse_http2_frame_header(ruvia::as_bytes(wire))->flags_ & flag_end_headers) != 0, n == 1000);
            ASSERT_EQ(peers.client_.feed(wire), ruvia::http2_feed_status::accepted);
            if (auto ev = peers.client_.next_event()) {
                promise.emplace(std::move(*ev));
            }
            wire.assign(wire.size(), '\0');
        }
        ASSERT_TRUE(promise && promise->push_promise());
        EXPECT_EQ(promise->push_promise()->request_.headers_[0].value(), val);
    }
}

TEST(Ruvia, http2_push_allows_bodyless_query_with_its_media_type) {
    http2_pair peers({.enable_push_ = true});
    const auto parent = peers.send_request();
    drain_events(peers.server_);
    constexpr std::array fields{ruvia::http_header_view{"Content-Type", "text/plain"}};
    ruvia::http_request_head_view query{.method_ = "QUERY", .authority_ = "example.test", .target_ = "/lookup"};
    EXPECT_TRUE(rejected_with(peers.server_.submit_push_request(parent, query), ruvia::http_submit_status::invalid_message));
    query.headers_ = fields;
    query.content_ = ruvia::http_request_content_plan::known_length(1);
    EXPECT_TRUE(rejected_with(peers.server_.submit_push_request(parent, query), ruvia::http_submit_status::invalid_message));
    query.content_ = ruvia::http_request_content_plan::streaming(0);
    EXPECT_TRUE(rejected_with(peers.server_.submit_push_request(parent, query), ruvia::http_submit_status::invalid_message));
    query.content_ = ruvia::http_request_content_plan::none();
    ASSERT_TRUE(peers.server_.submit_push_request(parent, query));
    query.content_ = ruvia::http_request_content_plan::known_length(0);
    const auto empty = peers.server_.submit_push_request(parent, query);
    ASSERT_TRUE(empty);
    EXPECT_TRUE(empty->stream_ended());
    EXPECT_EQ(empty->declared_content_length(), 0U);
    const auto local = empty->build_request();
    EXPECT_EQ(local.header("content-length"), "0");
    peers.to_client();
    const auto log = drain_log(peers.client_);
    ASSERT_EQ(log.pushes_.size(), 2U);
    const auto& request = log.pushes_.front().request_;
    EXPECT_EQ(request.method_, "QUERY");
    ASSERT_EQ(request.headers_.size(), 1U);
    EXPECT_EQ(request.headers_[0].value(), "text/plain");
    const auto& promised = log.pushes_.back();
    EXPECT_EQ(promised.promised_stream_id_, empty->stream_id());
    ASSERT_EQ(promised.request_.headers_.size(), 2U);
    EXPECT_EQ(promised.request_.headers_[1].name(), "content-length");
    EXPECT_EQ(promised.request_.headers_[1].value(), "0");
}

TEST(Ruvia, http2_push_rejects_malformed_query_media_type_in_both_directions) {
    http2_pair peers({.enable_push_ = true});
    const auto parent = peers.send_request();
    drain_events(peers.server_);
    constexpr std::array fields{ruvia::http_header_view{"Content-Type", "text/plain; charset="}};
    const ruvia::http_request_head_view query{.method_ = "QUERY", .authority_ = "example.test", .headers_ = fields, .field_source_ = ruvia::http_request_field_source::forwarded};
    EXPECT_TRUE(rejected_with(peers.server_.submit_push_request(parent, query), ruvia::http_submit_status::invalid_message));
    EXPECT_TRUE(ruvia::test::drain_output(peers.server_).empty());

    const auto block = request_block("QUERY", "/lookup", {{"content-type", fields.front().value()}});
    ASSERT_EQ(feed_wire(peers.client_, push_promise_frame(parent, 2, block)), ruvia::http2_feed_status::accepted);
    EXPECT_FALSE(peers.client_.next_event());
    EXPECT_EQ(ruvia::test::drain_output(peers.client_), rst_stream_frame(2, ruvia::http2_error_code::protocol_error));
    const auto response = make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, parent, status_block("200"));
    EXPECT_EQ(feed_and_log(peers.client_, response).log_.sequence_, "HE");
}

TEST(Ruvia, http2_push_requires_explicit_authority_and_resets_only_the_promise) {
    http2_pair peers({.enable_push_ = true});
    const auto parent = peers.send_request();
    drain_events(peers.server_);
    EXPECT_TRUE(rejected_with(peers.server_.submit_push_request(parent, {.scheme_ = "custom"}), ruvia::http_submit_status::invalid_message));
    EXPECT_TRUE(ruvia::test::drain_output(peers.server_).empty());

    // A regular request may fall back to Host. A promise must carry :authority.
    const auto block = encode_headers({{":method", "GET"}, {":scheme", "https"}, {":path", "/asset"}, {"host", "example.test"}});
    ASSERT_EQ(feed_wire(peers.client_, push_promise_frame(parent, 2, block)), ruvia::http2_feed_status::accepted);
    EXPECT_FALSE(peers.client_.next_event());
    EXPECT_EQ(ruvia::test::drain_output(peers.client_), rst_stream_frame(2, ruvia::http2_error_code::protocol_error));
    const auto response = make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, parent, status_block("200"));
    EXPECT_EQ(feed_and_log(peers.client_, response).log_.sequence_, "HE");
}

TEST(Ruvia, http2_push_rejects_continue_expectation_only_on_the_promised_stream) {
    http2_pair peers({.enable_push_ = true});
    const auto parent = peers.send_request();
    drain_events(peers.server_);

    const auto invalid = request_block("GET", "/upload", {{"expect", "example"}, {"expect", "other, 100-Continue"}});
    ASSERT_EQ(feed_wire(peers.client_, push_promise_frame(parent, 2, invalid)), ruvia::http2_feed_status::accepted);
    EXPECT_FALSE(peers.client_.next_event());
    EXPECT_EQ(ruvia::test::drain_output(peers.client_), rst_stream_frame(2, ruvia::http2_error_code::protocol_error));

    const auto valid = request_block("GET", "/asset", {{"expect", "example=\"x,100-continue,y\""}});
    EXPECT_EQ(feed_and_log(peers.client_, push_promise_frame(parent, 4, valid)).log_.sequence_, "P");
    const auto response = make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, parent, status_block("200"));
    EXPECT_EQ(feed_and_log(peers.client_, response).log_.sequence_, "HE");
}

TEST(Ruvia, http2_push_rejects_no_store_without_rejecting_no_cache_or_the_parent) {
    http2_pair peers({.enable_push_ = true});
    const auto parent = peers.send_request();
    drain_events(peers.server_);
    constexpr std::array fields{ruvia::http_header_view{"Cache-Control", "max-age=0"}, ruvia::http_header_view{"cache-control", "No-Store"}};
    EXPECT_TRUE(rejected_with(peers.server_.submit_push_request(parent, {.authority_ = "example.test", .headers_ = fields}), ruvia::http_submit_status::invalid_message));

    constexpr std::array cacheable{ruvia::http_header_view{"Cache-Control", "no-cache, custom=\"x,no-store,y\""}};
    const auto promise = peers.server_.submit_push_request(parent, {.authority_ = "example.test", .headers_ = cacheable});
    ASSERT_TRUE(promise);
    EXPECT_EQ(promise->stream_id(), 2U);
    peers.to_client();
    EXPECT_EQ(drain_log(peers.client_).sequence_, "P");

    const auto block = request_block("HEAD", "/private", {{"cache-control", "max-age=0"}, {"cache-control", "No-Store"}});
    ASSERT_EQ(feed_wire(peers.client_, push_promise_frame(parent, 4, block)), ruvia::http2_feed_status::accepted);
    EXPECT_FALSE(peers.client_.next_event());
    EXPECT_EQ(ruvia::test::drain_output(peers.client_), rst_stream_frame(4, ruvia::http2_error_code::protocol_error));
    const auto response = make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, parent, status_block("200"));
    EXPECT_EQ(feed_and_log(peers.client_, response).log_.sequence_, "HE");
}

TEST(Ruvia, http2_malformed_push_on_connected_stream_resets_both_streams) {
    http2_pair peers({.enable_push_ = true});
    const auto tunnel = peers.send_request({.method_ = "CONNECT", .authority_ = "example.test:443"});
    drain_events(peers.server_);
    ASSERT_TRUE(peers.server_.submit_connect_response_head(tunnel, ruvia::http_response{}));
    peers.to_client();
    drain_events(peers.client_);

    const auto malformed = request_block("GET", "/asset", {{"connection", "close"}});
    const auto fed = feed_and_log(peers.client_, push_promise_frame(tunnel, 2, malformed));
    ASSERT_EQ(fed.log_.sequence_, "C");
    EXPECT_EQ(fed.log_.closes_.front().stream_id(), tunnel);
    const auto resets = take_frames(peers.client_);
    ASSERT_EQ(resets.size(), 2U);
    EXPECT_TRUE(has_frame(resets, ruvia::http2_frame_type::rst_stream, static_cast<std::uint32_t>(tunnel)));
    EXPECT_TRUE(has_frame(resets, ruvia::http2_frame_type::rst_stream, 2));
    for (const auto& reset : resets) {
        EXPECT_EQ(read_u32(reset.payload_), static_cast<std::uint32_t>(ruvia::http2_error_code::protocol_error));
    }
    EXPECT_FALSE(peers.client_.connection_error());
}

TEST(Ruvia, http2_inflight_promise_after_parent_reset_closes_skipped_push_ids) {
    using status = ruvia::http_submit_status;
    http2_pair peers({.enable_push_ = true});
    const auto parent = peers.send_request();
    ASSERT_EQ(peers.client_.submit_reset(parent, ruvia::http2_error_code::cancel), status::accepted);
    (void)take_frames(peers.client_);

    const auto promise = push_promise_frame(parent, 4, request_block("GET", "/asset"));
    ASSERT_EQ(peers.client_.feed(promise), ruvia::http2_feed_status::accepted);
    EXPECT_FALSE(peers.client_.next_event());
    EXPECT_EQ(ruvia::test::drain_output(peers.client_), rst_stream_frame(4, ruvia::http2_error_code::cancel));
    for (const auto id : {2U, 4U}) {
        EXPECT_EQ(peers.client_.submit_reset(id, ruvia::http2_error_code::cancel), status::closed);
        EXPECT_EQ(peers.client_.submit_priority_update(id, {}), status::closed);
    }
    EXPECT_EQ(peers.client_.submit_priority_update(6, {}), status::invalid_state);
    EXPECT_FALSE(peers.client_.wants_write());
}

TEST(Ruvia, http2_parent_reset_cancels_fragmented_push_and_keeps_hpack_state) {
    const std::string block(
        "\x82\x87\x01\x01"
        "a"
        "\x84\x40\x01"
        "x"
        "\x01"
        "y",
        11);
    for (const std::size_t split : {std::size_t{3}, std::size_t{8}, block.size()}) {
        http2_pair peers({.enable_push_ = true});
        const auto pid = require_http2(peers.client_.submit_request_head({.authority_ = "a"}));
        const auto other = require_http2(peers.client_.submit_request_head({.authority_ = "a"}));
        (void)ruvia::test::drain_output(peers.client_);

        ASSERT_EQ(feed_wire(peers.client_, make_frame(ruvia::http2_frame_type::push_promise, 0, pid, u32_bytes(2) + block.substr(0, split))), ruvia::http2_feed_status::accepted);
        ASSERT_TRUE(peers.client_.header_block_in_progress());
        ASSERT_EQ(peers.client_.submit_reset(pid, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        const auto rst = take_frames(peers.client_);
        ASSERT_EQ(rst.size(), 2U);
        EXPECT_TRUE(rst[0].header_.stream_id_ == pid && rst[1].header_.stream_id_ == 2U && read_u32(rst[1].payload_) == static_cast<std::uint32_t>(ruvia::http2_error_code::cancel));

        const auto cont = make_frame(ruvia::http2_frame_type::continuation, flag_end_headers, pid, std::string_view(block).substr(split));
        if (split != block.size()) {
            EXPECT_EQ(peers.client_.feed(std::string_view(cont).substr(0, ruvia::http2_frame_header_bytes)), ruvia::http2_feed_status::accepted);
            EXPECT_TRUE(peers.client_.header_block_in_progress());
            EXPECT_EQ(peers.client_.feed(std::string_view(cont).substr(ruvia::http2_frame_header_bytes)), ruvia::http2_feed_status::accepted);
        } else {
            EXPECT_EQ(peers.client_.feed(cont), ruvia::http2_feed_status::accepted);
        }
        EXPECT_FALSE(peers.client_.header_block_in_progress() || peers.client_.next_event());
        EXPECT_FALSE(peers.client_.wants_write());  // No second CANCEL at END_HEADERS.
        ASSERT_EQ(feed_wire(peers.client_, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 2, "\x88")), ruvia::http2_feed_status::accepted);
        EXPECT_FALSE(peers.client_.next_event());

        const auto fed = feed_and_log(peers.client_, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, other, std::string_view("\x88\xbe", 2)));
        ASSERT_EQ(fed.log_.sequence_, "HE");
        const auto h = fed.log_.responses_[0].head_.headers();
        ASSERT_TRUE(h.size() == 1U && h[0].name() == "x" && h[0].value() == "y");
    }
}

TEST(Ruvia, http2_peer_settings_reflect_directional_capabilities) {
    auto client = client_without_preface();
    ASSERT_EQ(feed_wire(client, settings_frame()), ruvia::http2_feed_status::accepted);
    ASSERT_TRUE(client.peer_settings());
    EXPECT_FALSE(client.peer_settings()->enable_push_);
    ASSERT_EQ(feed_wire(client, settings_frame(setting_payload(ruvia::http2_setting_id::enable_connect_protocol, 1))), ruvia::http2_feed_status::accepted);
    EXPECT_TRUE(client.peer_settings()->enable_connect_protocol_);

    auto server = server_without_preface();
    ASSERT_EQ(feed_wire(server, client_preface(setting_payload(ruvia::http2_setting_id::enable_connect_protocol, 1))), ruvia::http2_feed_status::accepted);
    ASSERT_TRUE(server.peer_settings());
    EXPECT_TRUE(server.peer_settings()->enable_push_);
    EXPECT_FALSE(server.peer_settings()->enable_connect_protocol_);
    ASSERT_EQ(feed_wire(server, settings_frame(setting_payload(ruvia::http2_setting_id::enable_push, 0))), ruvia::http2_feed_status::accepted);
    EXPECT_FALSE(server.peer_settings()->enable_push_);
}

TEST(Ruvia, http2_push_lifecycle_cancellation_batch_reset_and_disabled_peer) {
    // 1. Disabled push rejected; enabled push survives parent completion & sibling cancellation.
    {
        http2_pair disabled({.enable_push_ = false});
        const auto pid = disabled.send_request();
        drain_events(disabled.server_);
        EXPECT_EQ(disabled.server_.submit_push_request(pid, {.authority_ = "example.test"}), tl::unexpected(ruvia::http_submit_status::peer_capability_unavailable));
    }
    {
        http2_pair peers({.enable_push_ = true});
        const auto pid = peers.send_request({.authority_ = "example.test", .target_ = "/page"});
        drain_events(peers.server_);
        const ruvia::http_request_head_view push{.authority_ = "example.test", .target_ = "/skip.css"};
        apply_peer_header_limit(peers.server_, 0);
        EXPECT_TRUE(rejected_with(peers.server_.submit_push_request(pid, push), ruvia::http_submit_status::invalid_message));
        EXPECT_FALSE(peers.server_.wants_write());
        apply_peer_header_limit(peers.server_, 1024);
        const auto c_id = require_http2(peers.server_.submit_push_request(pid, push)).stream_id();
        EXPECT_EQ(c_id, 2U);
        const auto k_id = require_http2(peers.server_.submit_push_request(pid, {.authority_ = "example.test", .target_ = "/keep.css"})).stream_id();
        ASSERT_EQ(submit_buffered_response(peers.server_, pid, ruvia::http_response{}), ruvia::http_submit_status::accepted);
        peers.to_client();
        EXPECT_EQ(drain_log(peers.client_).sequence_, "PPHE");
        EXPECT_EQ(peers.client_.stream_receive_status(pid), ruvia::http2_stream_receive_status::closed);

        ASSERT_EQ(peers.client_.submit_reset(c_id, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        peers.to_server();
        const auto slog = drain_log(peers.server_);
        ASSERT_TRUE(slog.sequence_ == "C" && slog.closes_[0].stream_id() == c_id && slog.closes_[0].error() == ruvia::http2_error_code::cancel);

        ASSERT_TRUE(peers.server_.submit_streaming_response_head(k_id, ruvia::http_response{}, ruvia::http_response_trailer_intent::present).has_value());
        ASSERT_EQ(peers.server_.submit_data(k_id, "a{}", ruvia::http_stream_end::keep_open, 65535).status_, ruvia::http_data_submit_status::complete);
        const std::array f{ruvia::http_header_view{"x-finished", "yes"}};
        ASSERT_EQ(peers.server_.finish_response(k_id, ruvia::validate_http_response_trailers(f)), ruvia::http_finish_status::accepted);
        peers.to_client();
        {
            auto klog = drain_log(peers.client_, /*hold_credit=*/true);
            ASSERT_TRUE(klog.sequence_ == "HDE" && klog.text(k_id) == "a{}" && klog.ends_[0].trailers_[0].value() == "yes");
            EXPECT_EQ(peers.client_.stream_receive_status(k_id), ruvia::http2_stream_receive_status::ended);
        }
        EXPECT_EQ(peers.client_.stream_receive_status(k_id), ruvia::http2_stream_receive_status::closed);
    }
    // 2. Push + response head + reset in one batch preserves all 3 events and leaves parent healthy.
    {
        http2_pair peers({.enable_push_ = true});
        const auto pid = peers.send_request();
        drain_events(peers.server_);
        const auto id = require_http2(peers.server_.submit_push_request(pid, {.authority_ = "example.test", .target_ = "/reset"})).stream_id();
        ASSERT_TRUE(peers.server_.submit_streaming_response_head(id, ruvia::http_response{}).has_value());
        ASSERT_EQ(peers.server_.submit_reset(id, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        peers.to_client();
        EXPECT_EQ(drain_log(peers.client_).sequence_, "PHC");
        ruvia::http_response r;
        r.body("parent");
        ASSERT_EQ(submit_buffered_response(peers.server_, pid, r), ruvia::http_submit_status::accepted);
        peers.to_client();
        EXPECT_EQ(drain_log(peers.client_).text(pid), "parent");
    }
}

TEST(Ruvia, http2_push_concurrency_reservation_abandonment_and_lease_retention) {
    // 1. Reservations do not consume peer concurrency until response HEADERS (1xx/2xx); declining an unopened push does not free the active slot.
    {
        http2_pair peers({.settings_ = {.max_concurrent_streams_ = 1}, .enable_push_ = true}, {.settings_ = {.max_concurrent_streams_ = 1}});
        const auto pid = peers.send_request();
        drain_events(peers.server_);

        ASSERT_EQ(peers.client_.submit_max_concurrent_streams(0), ruvia::http_submit_status::accepted);
        peers.to_server();
        peers.to_client();
        const auto p1 = require_http2(peers.server_.submit_push_request(pid, {.authority_ = "example.test", .target_ = "/one"})).stream_id();
        const auto p2 = require_http2(peers.server_.submit_push_request(pid, {.authority_ = "example.test", .target_ = "/two"})).stream_id();
        const auto p3 = require_http2(peers.server_.submit_push_request(pid, {.authority_ = "example.test", .target_ = "/three"})).stream_id();
        peers.to_client();
        ASSERT_EQ(drain_log(peers.client_).sequence_, "PPP");
        const ruvia::http_interim_response_head hints(ruvia::http_status::early_hints);
        EXPECT_TRUE(rejected_with(peers.server_.submit_interim_response_head(p1, hints), ruvia::http_response_head_error::peer_stream_limit_reached));
        EXPECT_FALSE(peers.server_.wants_write());

        ASSERT_EQ(peers.client_.submit_max_concurrent_streams(1), ruvia::http_submit_status::accepted);
        peers.to_server();
        peers.to_client();
        ASSERT_TRUE(peers.server_.submit_interim_response_head(p1, hints).has_value());
        EXPECT_TRUE(rejected_with(peers.server_.submit_streaming_response_head(p2, ruvia::http_response{}), ruvia::http_response_head_error::peer_stream_limit_reached));
        peers.to_client();
        ASSERT_EQ(drain_log(peers.client_).sequence_, "I");

        // REFUSED_STREAM declines unopened p2 without releasing p1's slot.
        ASSERT_EQ(peers.client_.submit_reset(p2, ruvia::http2_error_code::refused_stream), ruvia::http_submit_status::accepted);
        peers.to_server();
        ASSERT_EQ(drain_log(peers.server_).closes_[0].error(), ruvia::http2_error_code::refused_stream);
        EXPECT_TRUE(rejected_with(peers.server_.submit_streaming_response_head(p3, ruvia::http_response{}), ruvia::http_response_head_error::peer_stream_limit_reached));

        ASSERT_EQ(submit_buffered_response(peers.server_, p1, ruvia::http_response{}), ruvia::http_submit_status::accepted);
        ASSERT_EQ(submit_buffered_response(peers.server_, p3, ruvia::http_response{}), ruvia::http_submit_status::accepted);
        peers.to_client();
        EXPECT_EQ(drain_log(peers.client_).sequence_, "HEHE");
    }
    // 2. Finishing a pushed stream frees peer concurrency even while its request lease is retained.
    for (const bool with_trailers : {false, true}) {
        http2_pair peers({.enable_push_ = true});
        const auto pid = peers.send_request();
        drain_events(peers.server_);
        ASSERT_EQ(feed_wire(peers.server_, settings_frame(setting_payload(ruvia::http2_setting_id::max_concurrent_streams, 1))), ruvia::http2_feed_status::accepted);
        const auto first = peers.server_.submit_push_request(pid, {.authority_ = "example.test", .target_ = "/one"});
        const auto second = peers.server_.submit_push_request(pid, {.authority_ = "example.test", .target_ = "/two"});
        ASSERT_TRUE(first && second);
        ASSERT_TRUE(peers.server_.submit_streaming_response_head(first->stream_id(), ruvia::http_response{}, with_trailers ? ruvia::http_response_trailer_intent::present : ruvia::http_response_trailer_intent::none).has_value());
        EXPECT_TRUE(rejected_with(peers.server_.submit_streaming_response_head(second->stream_id(), ruvia::http_response{}), ruvia::http_response_head_error::peer_stream_limit_reached));
        const std::array f{ruvia::http_header_view{"x-final", "done"}};
        EXPECT_EQ(peers.server_.finish_response(first->stream_id(), ruvia::validate_http_response_trailers(with_trailers ? std::span<const ruvia::http_header_view>(f) : std::span<const ruvia::http_header_view>{})), ruvia::http_finish_status::accepted);
        EXPECT_TRUE(peers.server_.submit_streaming_response_head(second->stream_id(), ruvia::http_response{}).has_value());
        EXPECT_EQ(first->request_view().path_, "/one");
    }
}

TEST(Ruvia, http2_push_goaway_repeated_promises_and_flood_isolation) {
    // 1. Server GOAWAY releases pending push, ignores completed push, and scales past concurrency limit.
    {
        http2_pair peers({.enable_push_ = true});
        const auto pid = peers.send_request();
        drain_events(peers.server_);
        const auto pending = peers.server_.submit_push_request(pid, {.authority_ = "example.test", .target_ = "/pending"});
        const auto done = peers.server_.submit_push_request(pid, {.authority_ = "example.test", .target_ = "/done"});
        ASSERT_TRUE(pending && done);
        ruvia::http_response r;
        r.body("ok");
        ASSERT_EQ(submit_buffered_response(peers.server_, done->stream_id(), r), ruvia::http_submit_status::accepted);
        const auto g = feed_and_log(peers.server_, goaway_frame_wire(0));
        ASSERT_TRUE(g.log_.sequence_ == "GC" && g.log_.closes_[0].stream_id() == pending->stream_id());
        EXPECT_TRUE(rejected_with(peers.server_.submit_streaming_response_head(pending->stream_id(), ruvia::http_response{}), ruvia::http_response_head_error::closed));
        EXPECT_EQ(done->request_view().path_, "/done");
    }
    for (const bool drop_before_drain : {false, true}) {
        const std::size_t n = drop_before_drain ? 130U : 300U;
        http2_pair peers({.enable_push_ = true});
        const auto pid = peers.send_request();
        auto held = drain_log(peers.server_).requests_;
        for (std::size_t i = 0; i < n; ++i) {
            held.push_back(require_http2(peers.server_.submit_push_request(pid, {.authority_ = "example.test", .target_ = "/asset"})));
            (void)ruvia::test::drain_output(peers.server_);
        }
        ASSERT_EQ(feed_wire(peers.server_, goaway_frame_wire(0)), ruvia::http2_feed_status::accepted);
        if (drop_before_drain) {
            held.clear();
        }
        const auto log = drain_log(peers.server_);
        ASSERT_TRUE(log.goaways_.size() == 1U && log.closes_.size() == n);
        EXPECT_EQ(log.closes_.back().stream_id(), 2U * n);
    }
    // 2. Reserved pushes don't crowd out 128 client streams; 511 remote promises don't starve client submit.
    {
        http2_pair peers({.enable_push_ = true});
        std::vector<ruvia::http_stream_request_head_event> held;
        const auto p = peers.send_request();
        for (auto& h : drain_log(peers.server_).requests_) {
            held.push_back(std::move(h));
        }
        ASSERT_TRUE(peers.server_.submit_push_request(p, {.authority_ = "example.test", .target_ = "/p"}).has_value());
        (void)ruvia::test::drain_output(peers.server_);
        for (int i = 0; i < 127; ++i) {
            (void)peers.send_request();
            for (auto& h : drain_log(peers.server_).requests_) {
                held.push_back(std::move(h));
            }
        }
        EXPECT_TRUE(held.size() == 128U && ruvia::test::drain_output(peers.server_).empty());
    }
    {
        http2_pair peers({.enable_push_ = true});
        const auto pid = require_http2(peers.client_.submit_request_head({.authority_ = "example.test"}));
        (void)ruvia::test::drain_output(peers.client_);
        const auto pb = request_block("GET", "/p");
        for (std::uint32_t i = 1; i <= 511; ++i) {
            ASSERT_EQ(feed_wire(peers.client_, push_promise_frame(pid, i * 2, pb)), ruvia::http2_feed_status::accepted);
            drain_events(peers.client_);
        }
        EXPECT_TRUE(peers.client_.submit_request_head({.authority_ = "example.test"}).has_value());
    }
    // 3. Repeated push/cancel/response rounds preserve retained promise & copy before owner mutation.
    {
        http2_pair peers({.enable_push_ = true});
        const auto pid = peers.send_request();
        drain_events(peers.server_);
        std::string method = "GET", scheme = "https", auth = "example.test", path = "/retained";
        const auto first = peers.server_.submit_push_request(pid, {.method_ = method, .scheme_ = scheme, .authority_ = auth, .target_ = path});
        ASSERT_TRUE(first.has_value());
        method = "PUT";
        scheme = "http";
        auth = "other.test";
        path = "/mutated";
        EXPECT_EQ(first->request_view().path_, "/retained");
        peers.to_client();
        const auto retained = peers.client_.next_event();
        ASSERT_EQ(peers.client_.submit_reset(first->stream_id(), ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        peers.to_server();
        drain_events(peers.server_);
        for (std::size_t i = 0; i < 32; ++i) {
            const auto push = require_http2(peers.server_.submit_push_request(pid, {.authority_ = "example.test", .target_ = "/asset"}));
            peers.to_client();
            ASSERT_EQ(drain_log(peers.client_).sequence_, "P");
            if (i % 2 == 0) {
                ASSERT_EQ(peers.client_.submit_reset(push.stream_id(), ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
                peers.to_server();
                EXPECT_EQ(drain_log(peers.server_).sequence_, "C");
            } else {
                ruvia::http_response resp;
                resp.body("asset");
                ASSERT_EQ(submit_buffered_response(peers.server_, push.stream_id(), resp), ruvia::http_submit_status::accepted);
                peers.to_client();
                EXPECT_EQ(drain_log(peers.client_).sequence_, "HDE");
            }
            EXPECT_EQ(retained->push_promise()->request_.target_, "/retained");
        }
        std::string big_path(16 * 1024, 'p');
        big_path.front() = '/';
        ASSERT_TRUE(peers.server_.submit_push_request(pid, {.authority_ = "example.test", .target_ = big_path}).has_value());
        peers.to_client();
        EXPECT_EQ(drain_log(peers.client_).pushes_[0].request_.target_, big_path);
    }
}

TEST(Ruvia, http2_push_goaway_cancels_only_unopened_reservations) {
    using error = ruvia::http2_error_code;
    for (const bool local_drain : {false, true}) {
        http2_pair peers({.enable_push_ = true});
        const auto parent = peers.send_request();
        drain_events(peers.server_);
        const auto active = require_http2(peers.server_.submit_push_request(parent, {.authority_ = "example.test", .target_ = "/active"})).stream_id();
        const auto reserved = require_http2(peers.server_.submit_push_request(parent, {.authority_ = "example.test", .target_ = "/reserved"})).stream_id();
        ASSERT_TRUE(peers.server_.submit_streaming_response_head(active, ruvia::http_response{}));
        peers.to_client();
        ASSERT_EQ(drain_log(peers.client_).sequence_, "PPH");

        auto& endpoint = local_drain ? peers.client_ : peers.server_;
        if (local_drain) {
            ASSERT_EQ(endpoint.begin_drain(), ruvia::http_submit_status::accepted);
        } else {
            ASSERT_EQ(feed_wire(endpoint, goaway_frame_wire(static_cast<std::uint32_t>(reserved))), ruvia::http2_feed_status::accepted);
        }
        const auto events = drain_log(endpoint);
        ASSERT_EQ(events.sequence_, local_drain ? "C" : "GC");
        EXPECT_EQ(events.closes_.front().stream_id(), reserved);
        EXPECT_EQ(events.closes_.front().source(), ruvia::http_stream_close_source::local);
        EXPECT_EQ(events.closes_.front().error(), error::cancel);
        if (local_drain) {
            peers.to_server();
            EXPECT_EQ(drain_log(peers.server_).sequence_, "CG");
        }
        EXPECT_TRUE(rejected_with(peers.server_.submit_streaming_response_head(reserved, ruvia::http_response{}), ruvia::http_response_head_error::closed));
        ASSERT_EQ(peers.server_.submit_data(active, "ok", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
        ASSERT_EQ(submit_buffered_response(peers.server_, parent, {}), ruvia::http_submit_status::accepted);
        peers.to_client();
        const auto finished = drain_log(peers.client_);
        EXPECT_EQ(finished.text(active), "ok");
        EXPECT_TRUE(finished.ended(active) && finished.ended(parent));
        EXPECT_TRUE(peers.client_.drained() && peers.server_.drained());
    }
}

TEST(Ruvia, http2_push_drain_distinguishes_fragmented_promise_and_open_response) {
    for (const bool opening_response : {false, true}) {
        http2_pair peers({.enable_push_ = true});
        const auto parent = peers.send_request();
        drain_events(peers.server_);
        const auto block = request_block("GET", "/asset");
        if (opening_response) {
            ASSERT_EQ(feed_and_log(peers.client_, push_promise_frame(parent, 2, block)).log_.sequence_, "P");
        }
        const auto start = opening_response ? make_frame(ruvia::http2_frame_type::headers, 0, 2, status_block("200")) : push_promise_frame(parent, 2, block, 0);
        ASSERT_EQ(feed_wire(peers.client_, start), ruvia::http2_feed_status::accepted);
        ASSERT_EQ(peers.client_.finish_drain(), ruvia::http_submit_status::accepted);
        const auto frames = take_frames(peers.client_);
        EXPECT_EQ(has_frame(frames, ruvia::http2_frame_type::rst_stream, 2), !opening_response);
        auto wire = make_frame(ruvia::http2_frame_type::continuation, flag_end_headers, opening_response ? 2 : parent);
        if (opening_response) {
            append_frame(wire, ruvia::http2_frame_type::data, flag_end_stream, 2, "asset");
        }
        append_frame(wire, ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, parent, status_block("200"));
        const auto finished = feed_and_log(peers.client_, wire);
        EXPECT_EQ(finished.status_, ruvia::http2_feed_status::accepted);
        EXPECT_EQ(finished.log_.sequence_, opening_response ? "HDEHE" : "HE");
        EXPECT_TRUE(peers.client_.drained());
    }
}

TEST(Ruvia, http2_push_rejects_incomplete_connect_and_discards_after_goaway) {
    // 1. Incomplete parent HEADERS rejects push.
    {
        http2_pair peers({.enable_push_ = true});
        ASSERT_EQ(feed_wire(peers.server_, make_frame(ruvia::http2_frame_type::headers, flag_end_stream, 1, request_block("GET", "/incomplete"))), ruvia::http2_feed_status::accepted);
        EXPECT_EQ(peers.server_.submit_push_request(1, {.authority_ = "example.test", .target_ = "/a"}), tl::unexpected(ruvia::http_submit_status::invalid_state));
        ASSERT_EQ(feed_wire(peers.server_, make_frame(ruvia::http2_frame_type::continuation, flag_end_headers, 1)), ruvia::http2_feed_status::accepted);
        drain_events(peers.server_);
    }
    // 2. CONNECT permits push until the successful response switches to a tunnel.
    {
        http2_pair peers({.enable_push_ = true});
        const auto cid = peers.send_request({.method_ = "CONNECT", .authority_ = "example.test:443"});
        ASSERT_TRUE(take_request_head(peers.server_).has_value());
        const auto push = peers.server_.submit_push_request(cid, {.authority_ = "example.test", .target_ = "/pushed"});
        ASSERT_TRUE(push);
        EXPECT_EQ(push->stream_id(), 2U);
        peers.to_client();
        EXPECT_EQ(drain_log(peers.client_).sequence_, "P");

        ASSERT_TRUE(peers.server_.submit_connect_response_head(cid, ruvia::http_response{}).has_value());
        EXPECT_TRUE(rejected_with(peers.server_.submit_push_request(cid, {.authority_ = "example.test", .target_ = "/a"}), ruvia::http_submit_status::invalid_state));
        peers.to_client();
        drain_events(peers.client_);
        const auto fed = feed_and_log(peers.client_, push_promise_frame(cid, 4, request_block("GET", "/bad")));
        ASSERT_TRUE(fed.log_.sequence_ == "C" && fed.log_.closes_[0].stream_id() == cid && !peers.client_.connection_error());
        const auto f = take_frames(peers.client_);
        ASSERT_EQ(f.size(), 2U);
        EXPECT_TRUE(f[0].header_.stream_id_ == cid && read_u32(f[0].payload_) == static_cast<std::uint32_t>(ruvia::http2_error_code::protocol_error));
        EXPECT_TRUE(f[1].header_.stream_id_ == 4U && read_u32(f[1].payload_) == static_cast<std::uint32_t>(ruvia::http2_error_code::cancel));
    }
    // 3. Draining client discards PUSH_PROMISE unanswered while keeping HPACK dynamic table synced.
    {
        http2_pair peers({.enable_push_ = true});
        const auto pid = peers.send_request();
        ASSERT_EQ(peers.client_.begin_drain(), ruvia::http_submit_status::accepted);
        (void)ruvia::test::drain_output(peers.client_);
        auto block = request_block("GET", "/refused");
        block.append("\x40\x05x-dyn\x04kept", 12);
        const auto pushed = feed_and_log(peers.client_, push_promise_frame(pid, 2, block));
        EXPECT_TRUE(pushed.log_.sequence_.empty() && ruvia::test::drain_output(peers.client_).empty());
        const auto resp = feed_and_log(peers.client_, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, pid, std::string_view("\x88\xbe", 2)));
        EXPECT_EQ(resp.log_.responses_[0].head_.header("x-dyn"), "kept");
    }
}

TEST(Ruvia, http2_connection_advertisements_state_validation_and_role_checks) {
    static_assert(![]<typename T = ruvia::http2_server_options> {
        return requires(T o) { o.enable_push_; };
    }());
    static_assert(![]<typename T = ruvia::http2_server_options> {
        return requires(T o) { o.receive_origin_advertisements_; };
    }());
    static_assert([]<typename T = ruvia::http2_client_options> {
        return requires(T o) { o.enable_push_; o.receive_origin_advertisements_; };
    }());

    const std::array<std::string_view, 1> origins{"https://example.test"};
    {
        http2_pair no_auth;
        ASSERT_EQ(no_auth.server_.submit_origin_advertisement(origins), ruvia::http_submit_status::accepted);
        no_auth.to_client();
        EXPECT_FALSE(no_auth.client_.next_event());
    }
    http2_pair peers({.enable_push_ = true, .receive_origin_advertisements_ = true});
    ASSERT_EQ(peers.server_.submit_origin_advertisement(origins), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.server_.submit_alternative_service_advertisement(0, origins[0], "h3=\":443\""), ruvia::http_submit_status::accepted);
    peers.to_client();
    const auto origin = peers.client_.next_event(), alt = peers.client_.next_event();
    ASSERT_TRUE(origin->origin_advertisement()->origins_[0] == origins[0] && alt->alternative_service_advertisement()->field_value_ == "h3=\":443\"");
    EXPECT_EQ(peers.client_.submit_origin_advertisement(origins), ruvia::http_submit_status::invalid_state);

    // Incomplete head, reserved push, closed stream, and CONNECT reject ALTSVC; peers ignore invalid targets.
    (void)peers.client_.submit_request_head({.authority_ = "example.test"});
    const auto req_wire = ruvia::test::drain_output(peers.client_);
    ASSERT_EQ(feed_wire(peers.server_, make_frame(ruvia::http2_frame_type::headers, flag_end_stream, 1, std::string_view(req_wire).substr(ruvia::http2_frame_header_bytes))), ruvia::http2_feed_status::accepted);
    EXPECT_EQ(peers.server_.submit_alternative_service_advertisement(1, "", "h3=\":443\""), ruvia::http_submit_status::invalid_state);
    ASSERT_EQ(feed_wire(peers.server_, make_frame(ruvia::http2_frame_type::continuation, flag_end_headers, 1)), ruvia::http2_feed_status::accepted);
    drain_events(peers.server_);
    EXPECT_EQ(peers.server_.submit_alternative_service_advertisement(1, "", "h3=\":443\""), ruvia::http_submit_status::accepted);

    const auto pushed_id = require_http2(peers.server_.submit_push_request(1, {.authority_ = "example.test", .target_ = "/pushed"})).stream_id();
    EXPECT_EQ(peers.server_.submit_alternative_service_advertisement(pushed_id, "", "h3=\":443\""), ruvia::http_submit_status::invalid_state);
    ASSERT_TRUE(peers.server_.submit_interim_response_head(pushed_id, ruvia::http_interim_response_head(ruvia::http_status::early_hints)).has_value());
    EXPECT_EQ(peers.server_.submit_alternative_service_advertisement(pushed_id, "", "h3=\":443\""), ruvia::http_submit_status::accepted);
    ruvia::http_response nc;
    nc.status(ruvia::http_status::no_content);
    ASSERT_EQ(submit_buffered_response(peers.server_, 1, nc), ruvia::http_submit_status::accepted);
    EXPECT_EQ(peers.server_.submit_alternative_service_advertisement(1, "", "h3=\":443\""), ruvia::http_submit_status::invalid_state);
    peers.to_client();
    EXPECT_TRUE(std::ranges::any_of(drain_log(peers.client_).altsvc_, [&](const auto& a) {
        return a.stream_id_ == pushed_id && a.field_value_ == "h3=\":443\"";
    }));

    const auto get_id = peers.send_request();
    drain_events(peers.server_);
    const auto cid = peers.send_request({.method_ = "CONNECT", .authority_ = "example.test:443"});
    drain_events(peers.server_);
    EXPECT_EQ(peers.server_.submit_alternative_service_advertisement(cid, "", "h3=\":443\""), ruvia::http_submit_status::invalid_state);
    ASSERT_TRUE(peers.server_.submit_connect_response_head(cid, ruvia::http_response{}).has_value());
    EXPECT_EQ(peers.server_.submit_alternative_service_advertisement(cid, "", "h3=\":443\""), ruvia::http_submit_status::invalid_state);
    const auto res_id = require_http2(peers.server_.submit_push_request(get_id, {.authority_ = "example.test", .target_ = "/reserved"})).stream_id();
    peers.to_client();
    drain_events(peers.client_);

    const auto v_tun = require_http2(ruvia::encode_http2_alternative_service_frame(static_cast<std::uint32_t>(cid), "", "h3=\":443\"", 16384));
    const auto v_idle = require_http2(ruvia::encode_http2_alternative_service_frame(99, "", "h3=\":443\"", 16384));
    for (const auto& ignored : {make_frame(ruvia::http2_frame_type::alternative_service, 0, cid, std::string(8, '\0')), std::string(ruvia::as_chars(v_idle)), make_frame(ruvia::http2_frame_type::alternative_service, 0, res_id, std::string(8, '\0')), make_frame(ruvia::http2_frame_type::origin, 0, res_id)}) {
        EXPECT_TRUE(peers.client_.feed(ignored) == ruvia::http2_feed_status::accepted && !peers.client_.next_event() && ruvia::test::drain_output(peers.client_).empty());
    }
    EXPECT_EQ(feed_wire(peers.server_, make_frame(ruvia::http2_frame_type::alternative_service, 0, res_id, std::string_view("\0\0h3=\":443\"", 11))), ruvia::http2_feed_status::accepted);
    EXPECT_FALSE(peers.server_.connection_error() || peers.client_.stream_aborted(cid));
    // A recognized ALTSVC on an established tunnel is not stream management.
    const auto fed = feed_and_log(peers.client_, ruvia::as_chars(v_tun));
    ASSERT_EQ(fed.log_.sequence_, "C");
    EXPECT_EQ(fed.log_.closes_.front().stream_id(), cid);
    EXPECT_EQ(ruvia::test::drain_output(peers.client_), rst_stream_frame(cid, ruvia::http2_error_code::protocol_error));
    EXPECT_FALSE(peers.client_.connection_error() || peers.client_.stream_aborted(get_id));
    EXPECT_EQ(alt->alternative_service_advertisement()->field_value_, "h3=\":443\"");
}

TEST(Ruvia, http2_later_goaway_does_not_reopen_advertisements_after_peer_failure) {
    http2_pair peers;
    const auto id = peers.send_request();
    drain_events(peers.server_);
    const auto result = feed_and_log(peers.server_, goaway_frame_wire(2, ruvia::http2_error_code::internal_error) + goaway_frame_wire(0));
    ASSERT_EQ(result.status_, ruvia::http2_feed_status::accepted);
    ASSERT_EQ(result.log_.goaways_.size(), 2U);
    EXPECT_EQ(result.log_.goaways_.back().error(), ruvia::http2_error_code::no_error);
    EXPECT_EQ(peers.server_.submit_alternative_service_advertisement(id, "", "h3=\":443\""), ruvia::http_submit_status::closed);
    EXPECT_EQ(submit_buffered_response(peers.server_, id, {}), ruvia::http_submit_status::accepted);
}

TEST(Ruvia, http2_priority_update_requires_peer_support_and_an_unfinished_response) {
    using status = ruvia::http_submit_status;
    auto client = client_without_preface();
    EXPECT_EQ(client.submit_priority_update(1, {}), status::peer_capability_unavailable);
    EXPECT_FALSE(client.wants_write());
    ASSERT_EQ(feed_wire(client, settings_frame()), ruvia::http2_feed_status::accepted);
    (void)ruvia::test::drain_output(client);
    EXPECT_EQ(client.submit_priority_update(1, {}), status::peer_capability_unavailable);
    EXPECT_FALSE(client.wants_write());

    http2_pair peers({.enable_push_ = true});
    const auto upload = peers.send_request({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()});
    drain_events(peers.server_);
    const auto push = require_http2(peers.server_.submit_push_request(upload, {.authority_ = "example.test", .target_ = "/asset"})).stream_id();
    ASSERT_EQ(submit_buffered_response(peers.server_, push, {}), status::accepted);
    ASSERT_EQ(submit_buffered_response(peers.server_, upload, {}), status::accepted);
    peers.to_client();
    ASSERT_EQ(drain_log(peers.client_).sequence_, "PHEHE");

    // The upload is still writable, but neither response can be reprioritized.
    EXPECT_EQ(peers.client_.submit_priority_update(push, {}), status::closed);
    EXPECT_EQ(peers.client_.submit_priority_update(upload, {}), status::closed);
    EXPECT_FALSE(peers.client_.wants_write());
    ASSERT_EQ(peers.client_.finish_request(upload), ruvia::http_finish_status::accepted);
    peers.to_server();
    EXPECT_TRUE(drain_log(peers.server_).ended(upload));
    EXPECT_EQ(peers.client_.submit_priority_update(upload, {}), status::closed);
    EXPECT_FALSE(peers.client_.wants_write());
}

TEST(Ruvia, http2_priority_update_and_snapshot_wire_order) {
    // 1. Role checks, 128 idle-stream budget, invalid IDs (0, 2), and zero-length on client.
    {
        http2_pair peers;
        EXPECT_EQ(peers.server_.submit_priority_update(1, {}), ruvia::http_submit_status::invalid_state);
        EXPECT_EQ(peers.client_.submit_priority_update(2, {}), ruvia::http_submit_status::invalid_state);
        for (std::uint32_t i = 0; i < 128; ++i) {
            ASSERT_EQ(peers.client_.submit_priority_update(i * 2 + 1, {.urgency_ = static_cast<std::uint8_t>(i == 0 ? 0 : 3), .incremental_ = i == 0}), ruvia::http_submit_status::accepted);
            peers.to_server();
            EXPECT_EQ(drain_log(peers.server_).sequence_, "Y");
        }
        ASSERT_EQ(peers.client_.submit_priority_update(255, {.urgency_ = 2}), ruvia::http_submit_status::accepted);
        peers.to_server();
        EXPECT_EQ(drain_log(peers.server_).sequence_, "Y");
        EXPECT_EQ(peers.client_.submit_priority_update(257, {}), ruvia::http_submit_status::peer_stream_limit_reached);
        EXPECT_FALSE(peers.client_.wants_write());
        EXPECT_EQ(feed_wire(peers.server_, make_frame(ruvia::http2_frame_type::priority_update, 0, 0, u32_bytes(257))), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(peers.server_.connection_error(), ruvia::http2_error_code::protocol_error);
    }
    {
        http2_pair active_peers({}, {.settings_ = {.max_concurrent_streams_ = 2}});
        ASSERT_EQ(active_peers.send_request(), 1U);
        EXPECT_EQ(drain_log(active_peers.server_).sequence_, "RE");
        ASSERT_EQ(active_peers.client_.submit_priority_update(3, {.urgency_ = 2}), ruvia::http_submit_status::accepted);
        active_peers.to_server();
        EXPECT_EQ(drain_log(active_peers.server_).sequence_, "Y");
        EXPECT_EQ(active_peers.client_.submit_priority_update(5, {}), ruvia::http_submit_status::peer_stream_limit_reached);
        EXPECT_FALSE(active_peers.client_.wants_write());
        EXPECT_EQ(feed_wire(active_peers.server_, make_frame(ruvia::http2_frame_type::priority_update, 0, 0, u32_bytes(5))), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(active_peers.server_.connection_error(), ruvia::http2_error_code::protocol_error);

        http2_pair released_peers({}, {.settings_ = {.max_concurrent_streams_ = 2}});
        ASSERT_EQ(released_peers.send_request(), 1U);
        EXPECT_EQ(drain_log(released_peers.server_).sequence_, "RE");
        ASSERT_EQ(released_peers.client_.submit_priority_update(3, {.urgency_ = 2}), ruvia::http_submit_status::accepted);
        released_peers.to_server();
        EXPECT_EQ(drain_log(released_peers.server_).sequence_, "Y");
        ASSERT_EQ(submit_buffered_response(released_peers.server_, 1, {}), ruvia::http_submit_status::accepted);
        released_peers.to_client();
        EXPECT_EQ(drain_log(released_peers.client_).sequence_, "HE");
        ASSERT_EQ(released_peers.client_.submit_priority_update(5, {.urgency_ = 1}), ruvia::http_submit_status::accepted);
        released_peers.to_server();
        EXPECT_EQ(drain_log(released_peers.server_).sequence_, "Y");
    }
    for (const auto id : {0U, 2U}) {
        http2_pair peers;
        EXPECT_EQ(feed_wire(peers.server_, make_frame(ruvia::http2_frame_type::priority_update, 0, 0, u32_bytes(id) + "u=")), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(peers.server_.connection_error(), ruvia::http2_error_code::protocol_error);
    }
    {
        http2_pair peers;
        EXPECT_EQ(feed_wire(peers.client_, make_frame(ruvia::http2_frame_type::priority_update, 0, 0)), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(peers.client_.connection_error(), ruvia::http2_error_code::protocol_error);
    }
    // 2. Request snapshot captures only the last idle PRIORITY_UPDATE in wire order.
    {
        http2_pair peers;
        ASSERT_EQ(peers.client_.submit_priority_update(1, {.urgency_ = 4}), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.client_.submit_priority_update(5, {.urgency_ = 2}), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.client_.submit_priority_update(1, {.urgency_ = 1, .incremental_ = true}), ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.client_.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()}));
        ASSERT_EQ(peers.client_.submit_priority_update(1, {.urgency_ = 7}), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.client_.submit_data(1, "x", ruvia::http_stream_end::end_stream, 1).consumed_bytes_, 1U);
        ASSERT_TRUE(peers.client_.submit_request_head({.authority_ = "example.test"}));
        ASSERT_TRUE(peers.client_.submit_request_head({.authority_ = "example.test"}));
        peers.to_server();
        const auto log = drain_log(peers.server_);
        ASSERT_EQ(log.sequence_, "YYYRYDERERE");
        EXPECT_TRUE(log.requests_[0].snapshot().priority_update_->request_priority().urgency_ == 1U && log.requests_[0].snapshot().priority_update_->request_priority().incremental_);
        EXPECT_FALSE(log.requests_[1].snapshot().priority_update_);
        EXPECT_EQ(log.requests_[2].snapshot().priority_update_->request_priority().urgency_, 2U);
    }
}

TEST(Ruvia, http2_priority_update_handles_long_fields_and_validates_targets_before_syntax) {
    const auto fields = "x=\"" + std::string(512, 'a') + "\", u=2, i";
    for (const auto split : {0U, 2U, 313U}) {
        auto server = started_server();
        const auto wire = make_frame(ruvia::http2_frame_type::priority_update, 0, 0, u32_bytes(0x80000001U) + fields);
        const auto offset = split == 0 ? 0 : ruvia::http2_frame_header_bytes + split;
        if (offset != 0) {
            ASSERT_EQ(feed_wire(server, std::string_view(wire).substr(0, offset)), ruvia::http2_feed_status::accepted);
            EXPECT_FALSE(server.next_event());
        }
        const auto update = feed_and_log(server, std::string_view(wire).substr(offset));
        ASSERT_EQ(update.log_.sequence_, "Y");
        EXPECT_EQ(update.log_.priorities_.front().element_id_, 1U);
        const auto request = feed_and_log(server, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 1, request_block("GET", "/")));
        ASSERT_EQ(request.log_.sequence_, "RE");
        const auto priority = request.log_.requests_.front().snapshot().priority_update_;
        ASSERT_TRUE(priority);
        EXPECT_EQ(priority->request_priority().urgency_, 2U);
        EXPECT_TRUE(priority->request_priority().incremental_);
    }
    for (const auto& [stream, target] : std::array{std::pair{1U, 1U}, std::pair{0U, 0U}, std::pair{0U, 2U}}) {
        auto server = started_server();
        const auto wire = make_frame(ruvia::http2_frame_type::priority_update, 0, stream, u32_bytes(target) + fields + ", u=");
        EXPECT_EQ(feed_wire(server, wire), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::protocol_error);
    }
    auto server = started_server();
    EXPECT_EQ(feed_wire(server, make_frame(ruvia::http2_frame_type::priority_update, 0, 0, "abc")), ruvia::http2_feed_status::protocol_failure);
    EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::frame_size_error);
}

TEST(Ruvia, http2_priority_update_idle_slot_counts_when_a_lower_request_opens) {
    http2_pair peers({}, {.settings_ = {.max_concurrent_streams_ = 1}});
    ASSERT_EQ(peers.client_.submit_priority_update(3, {.urgency_ = 1}), ruvia::http_submit_status::accepted);
    peers.to_server();
    ASSERT_EQ(drain_log(peers.server_).sequence_, "Y");

    // HEADERS, not PRIORITY_UPDATE, exceeds the limit (RFC 9113 §5.1.2).
    const auto refused = feed_and_log(peers.server_, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, 1, request_block("GET", "/")));
    ASSERT_EQ(refused.status_, ruvia::http2_feed_status::accepted);
    EXPECT_TRUE(refused.log_.requests_.empty());
    EXPECT_EQ(ruvia::test::drain_output(peers.server_), rst_stream_frame(1, ruvia::http2_error_code::refused_stream));

    ASSERT_EQ(peers.send_request(), 3U);
    const auto head = take_request_head(peers.server_);
    ASSERT_TRUE(head && head->priority_update());
    EXPECT_EQ(head->priority_update()->request_priority().urgency_, 1U);
}

TEST(Ruvia, http2_priority_update_sparse_idle_ids_and_lowered_request_limit) {
    http2_pair peers({.enable_push_ = true}, {.settings_ = {.max_concurrent_streams_ = 2}});
    ASSERT_EQ(peers.client_.submit_priority_update(5, {.urgency_ = 4}), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_priority_update(9, {.urgency_ = 1}), ruvia::http_submit_status::accepted);
    peers.to_server();
    EXPECT_EQ(drain_log(peers.server_).sequence_, "YY");

    ASSERT_EQ(peers.server_.submit_max_concurrent_streams(1), ruvia::http_submit_status::accepted);
    peers.to_client();
    EXPECT_EQ(peers.client_.submit_priority_update(9, {.urgency_ = 6}), ruvia::http_submit_status::peer_stream_limit_reached);
    EXPECT_EQ(peers.client_.submit_priority_update(11, {}), ruvia::http_submit_status::peer_stream_limit_reached);
    EXPECT_EQ(peers.client_.available_request_streams(2), 1U);
    const auto id = peers.send_request();
    ASSERT_EQ(id, 9U);
    const auto head = take_request_head(peers.server_);
    ASSERT_TRUE(head && head->snapshot().priority_update_);
    EXPECT_EQ(head->snapshot().priority_update_->request_priority().urgency_, 1U);
    const auto push = peers.server_.submit_push_request(id, {.authority_ = "example.test"});
    ASSERT_TRUE(push);
    peers.to_client();
    ASSERT_EQ(drain_log(peers.client_).sequence_, "P");
    ASSERT_EQ(peers.client_.submit_priority_update(push->stream_id(), {.urgency_ = 7}), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_priority_update(id, {.urgency_ = 2}), ruvia::http_submit_status::accepted);
    peers.to_server();
    const auto updates = drain_log(peers.server_);
    ASSERT_EQ(updates.sequence_, "YY");
    EXPECT_TRUE(updates.priorities_[0].push_);
    EXPECT_EQ(updates.priorities_[0].element_id_, push->stream_id());
    EXPECT_FALSE(updates.priorities_[1].push_);

    ASSERT_EQ(peers.client_.submit_reset(id, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_priority_update(11, {}), ruvia::http_submit_status::accepted);
    peers.to_server();
    EXPECT_EQ(drain_log(peers.server_).sequence_, "CY");
}

TEST(Ruvia, http2_idle_priority_replacement_obeys_acknowledged_concurrency_limit) {
    http2_pair peers({}, {.settings_ = {.max_concurrent_streams_ = 1}});
    ASSERT_EQ(peers.client_.submit_priority_update(3, {.urgency_ = 1}), ruvia::http_submit_status::accepted);
    peers.to_server();
    ASSERT_EQ(drain_log(peers.server_).sequence_, "Y");
    ASSERT_EQ(peers.server_.submit_max_concurrent_streams(0), ruvia::http_submit_status::accepted);
    const auto update = make_frame(ruvia::http2_frame_type::priority_update, 0, 0, u32_bytes(3) + "u=2");
    ASSERT_EQ(feed_and_log(peers.server_, update).log_.sequence_, "Y");
    peers.to_client();
    peers.to_server();
    EXPECT_EQ(feed_wire(peers.server_, update), ruvia::http2_feed_status::protocol_failure);
    EXPECT_EQ(peers.server_.connection_error(), ruvia::http2_error_code::protocol_error);
}

TEST(Ruvia, http2_active_priority_update_counts_idle_requests_after_limit_reduction) {
    http2_pair peers({}, {.settings_ = {.max_concurrent_streams_ = 2}});
    ASSERT_EQ(peers.send_request(), 1U);
    drain_events(peers.server_);
    ASSERT_EQ(peers.client_.submit_priority_update(3, {}), ruvia::http_submit_status::accepted);
    peers.to_server();
    ASSERT_EQ(drain_log(peers.server_).sequence_, "Y");
    ASSERT_EQ(peers.server_.submit_max_concurrent_streams(1), ruvia::http_submit_status::accepted);
    const auto update = make_frame(ruvia::http2_frame_type::priority_update, 0, 0, u32_bytes(1) + "u=2");
    ASSERT_EQ(feed_and_log(peers.server_, update).log_.sequence_, "Y");
    peers.to_client();
    peers.to_server();
    EXPECT_EQ(peers.client_.submit_priority_update(1, {.urgency_ = 2}), ruvia::http_submit_status::peer_stream_limit_reached);
    EXPECT_FALSE(peers.client_.wants_write());
    EXPECT_EQ(feed_wire(peers.server_, update), ruvia::http2_feed_status::protocol_failure);
    EXPECT_EQ(peers.server_.connection_error(), ruvia::http2_error_code::protocol_error);
}

TEST(Ruvia, http2_priority_update_request_capacity_respects_remaining_stream_ids) {
    http2_pair peers({}, {.settings_ = {.max_concurrent_streams_ = 2}});
    constexpr auto last = 0x7fffffffU;
    ASSERT_EQ(peers.client_.submit_priority_update(last - 2, {}), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_priority_update(last, {}), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.send_request(), last - 2);
    drain_events(peers.server_);
    ASSERT_EQ(peers.client_.submit_reset(last - 2, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
    EXPECT_EQ(peers.client_.available_request_streams(2), 1U);
    ASSERT_EQ(peers.send_request(), last);
    EXPECT_EQ(peers.client_.available_request_streams(2), 0U);
    EXPECT_TRUE(rejected_with(peers.client_.submit_request_head({.authority_ = "example.test"}), ruvia::http_submit_status::closed));
}

TEST(Ruvia, http2_cleartext_preface_frame_header_and_advertisement_codecs) {
    // 1. Cleartext prior-knowledge probe.
    EXPECT_EQ(ruvia::probe_http2_cleartext_preface(ruvia::as_bytes("GET / HTTP/1.1\r\n")), ruvia::http2_cleartext_preface_probe::http1);
    EXPECT_EQ(ruvia::probe_http2_cleartext_preface(ruvia::byte_view{}), ruvia::http2_cleartext_preface_probe::http1);
    EXPECT_EQ(ruvia::probe_http2_cleartext_preface(ruvia::as_bytes("PRI * HT")), ruvia::http2_cleartext_preface_probe::need_input);
    EXPECT_EQ(ruvia::probe_http2_cleartext_preface(ruvia::as_bytes(ruvia::http2_client_preface)), ruvia::http2_cleartext_preface_probe::complete_preface);
    EXPECT_EQ(ruvia::probe_http2_cleartext_preface(ruvia::as_bytes("PRI /not-http2\r\n")), ruvia::http2_cleartext_preface_probe::drop_connection);

    // 2. Frame header codec boundaries & reserved bit handling.
    std::array<std::byte, 11> storage{};
    storage.fill(std::byte{'#'});
    auto out = std::span(storage).subspan(1, ruvia::http2_frame_header_bytes);
    ASSERT_TRUE(ruvia::encode_http2_frame_header(out, 0xabcdef, static_cast<ruvia::http2_frame_type>(0xfe), 0x81, 0x7f123456));
    EXPECT_TRUE(storage.front() == std::byte{'#'} && storage.back() == std::byte{'#'});
    out[5] = std::byte{0xff};
    const auto dec = ruvia::parse_http2_frame_header(out);
    ASSERT_TRUE(dec && dec->length_ == 0xabcdefU && dec->type_ == 0xfeU && dec->flags_ == 0x81U && dec->stream_id_ == 0x7f123456U);
    std::array<std::byte, ruvia::http2_frame_header_bytes> untouched{};
    untouched.fill(std::byte{'#'});
    const auto sentinel = untouched;
    EXPECT_FALSE(ruvia::encode_http2_frame_header(std::span(untouched).first(8), 0, ruvia::http2_frame_type::data, 0, 1));
    EXPECT_FALSE(ruvia::parse_http2_frame_header(std::span(untouched).first(8)));
    EXPECT_FALSE(ruvia::encode_http2_frame_header(untouched, 0x1000000, ruvia::http2_frame_type::data, 0, 1));
    EXPECT_FALSE(ruvia::encode_http2_frame_header(untouched, 0, ruvia::http2_frame_type::data, 0, 0x80000000));
    EXPECT_EQ(untouched, sentinel);

    // 3. ORIGIN & ALTSVC frame codecs: exact payload budgets, limits, truncation, and association.
    const std::array<std::string_view, 2> origins{"https://example.test", "https://other.test"};
    const auto pbytes = static_cast<std::uint32_t>(4 + origins[0].size() + origins[1].size());
    const auto orig = ruvia::encode_http2_origin_frame(origins, pbytes);
    ASSERT_TRUE(orig && orig->size() == pbytes + ruvia::http2_frame_header_bytes);
    EXPECT_EQ(ruvia::decode_http_origin_advertisement(std::span(*orig).subspan(ruvia::http2_frame_header_bytes))->origins_.size(), 2U);
    EXPECT_EQ(ruvia::encode_http2_origin_frame(origins, pbytes - 1), tl::unexpected(ruvia::http_connection_advertisement_error::limit));
    EXPECT_EQ(ruvia::encode_http2_origin_frame(std::span<const std::string_view>{}, 0)->size(), ruvia::http2_frame_header_bytes);
    EXPECT_FALSE(ruvia::encode_http2_origin_frame(std::array<std::string_view, 1>{"https://example.test/path"}).has_value());
    const std::array<std::byte, 5> bad_orig{std::byte{0}, std::byte{3}, std::byte{'b'}, std::byte{'a'}, std::byte{'d'}};
    EXPECT_TRUE(ruvia::decode_http_origin_advertisement(bad_orig)->origins_.empty());
    EXPECT_FALSE(ruvia::decode_http_origin_advertisement(std::span(bad_orig).first(4)).has_value());

    std::string big_alt = R"(h3=":443"; ext=)";
    big_alt.resize(ruvia::http2_max_frame_size - 1, 'a');
    EXPECT_EQ(ruvia::encode_http2_alternative_service_frame(1, "", big_alt, ruvia::http2_max_frame_size), tl::unexpected(ruvia::http_connection_advertisement_error::limit));
    const auto alt = ruvia::encode_http2_alternative_service_frame(0, "https://[::1]:8443", R"(h3=":443"; ma=60)", 37);
    ASSERT_TRUE(alt.has_value());
    const auto adec = ruvia::decode_http2_alternative_service(0, std::span(*alt).subspan(ruvia::http2_frame_header_bytes));
    EXPECT_TRUE(adec && adec->origin_ == "https://[::1]:8443" && adec->field_value_ == R"(h3=":443"; ma=60)");
    EXPECT_EQ(ruvia::encode_http2_alternative_service_frame(0, "https://[::1]:8443", R"(h3=":443"; ma=60)", 35), tl::unexpected(ruvia::http_connection_advertisement_error::limit));
    EXPECT_FALSE(ruvia::encode_http2_alternative_service_frame(1, "https://example.test", "clear").has_value());
    EXPECT_FALSE(ruvia::decode_http2_alternative_service(1, std::span(*alt).subspan(ruvia::http2_frame_header_bytes)).has_value());
    EXPECT_FALSE(ruvia::encode_http2_alternative_service_frame(0, "", "clear").has_value());
    EXPECT_FALSE(ruvia::encode_http2_alternative_service_frame(1, "", "clear\r\n").has_value());
    std::array<std::byte, 32> payload{};
    payload.fill(std::byte{'#'});
    const auto before = payload;
    const auto invalid = ruvia::encode_http2_alternative_service_payload(payload, 1, "", R"(h3=":443", clear)");
    ASSERT_FALSE(invalid.has_value());
    EXPECT_EQ(invalid.error(), ruvia::http_connection_advertisement_error::invalid_field);
    EXPECT_EQ(payload, before);
    const auto received = ruvia::decode_http2_alternative_service(1, ruvia::as_bytes(std::string_view("\0\0h3", 4)));
    ASSERT_TRUE(received.has_value());
    EXPECT_EQ(received->field_value_, "h3");
}

#endif  // defined(RUVIA_ENABLE_HTTP2)
