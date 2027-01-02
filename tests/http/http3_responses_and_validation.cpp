#if defined(RUVIA_ENABLE_HTTP3)

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "http/http3_fixture.h"
#include "ruvia/byte_view.h"
#include "ruvia/http3_connection.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/websocket_handshake.h"

namespace {

using namespace ruvia::test::http3;

constexpr ruvia::http_request_head_view head_request_head{.method_ = "HEAD", .authority_ = "example.test", .target_ = "/resource"};

}  // namespace

TEST(Ruvia, http3_buffered_response_head_maps_status_fields_and_content_length) {
    http3_peers peers;
    http3_event_log request, client;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));

    ruvia::http_response response;
    response.header("X-Trace-Id", "trace-7");
    response.body("hello world");
    const auto plan = peers.server_.submit_response_head(0, response, std::time_t{1'700'000'000});
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->send_body());
    EXPECT_EQ(plan->content_length(), 11U);
    EXPECT_TRUE(rejected_with(peers.server_.submit_response_head(0, response, std::time_t{1'700'000'000}), ruvia::http_response_head_error::invalid_state));
    ASSERT_EQ(peers.server_.submit_data(0, response.body()).consumed_bytes_, 11U);
    ASSERT_EQ(peers.server_.finish_stream(0), ruvia::http_finish_status::accepted);

    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "HDE");
    const auto& head = client.headers_[0];
    EXPECT_FALSE(head.stream_ended_);
    EXPECT_EQ(head.status_->value(), 200);
    EXPECT_FALSE(head.field(":status"));
    EXPECT_EQ(head.field("x-trace-id"), "trace-7");
    EXPECT_FALSE(head.field("X-Trace-Id"));
    EXPECT_EQ(head.field("content-length"), "11");
    EXPECT_EQ(head.field("date"), "Tue, 14 Nov 2023 22:13:20 GMT");
    for (const auto& f : head.fields_) {
        EXPECT_TRUE(std::ranges::none_of(f.name_, [](char c) {
            return c >= 'A' && c <= 'Z';
        }));
    }
    EXPECT_EQ(client.data(0), "hello world");
}

TEST(Ruvia, http3_response_field_count_includes_generated_regular_fields) {
    http3_peers peers;
    http3_event_log request, client;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));

    std::array<ruvia::http_header_view, ruvia::max_http_header_fields + 1> hints;
    hints.fill({"link", "</style.css>; rel=preload; as=style"});
    const auto all_hints = std::span<const ruvia::http_header_view>(hints);
    EXPECT_TRUE(rejected_with(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints, all_hints)), ruvia::http_response_head_error::invalid_message));
    ASSERT_TRUE(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints, all_hints.first(ruvia::max_http_header_fields))).has_value());

    ruvia::http_response response;
    response.body("hello");
    for (std::size_t i = 0; i < ruvia::max_http_header_fields - 2; ++i) {
        response.header("X-Extra", "value", ruvia::http_response_header_mode::append);
    }
    response.header("X-Overflow", "one extra regular field");
    EXPECT_TRUE(rejected_with(peers.server_.submit_response_head(0, response, std::time_t{1'700'000'000}), ruvia::http_response_head_error::invalid_message));
    response.remove_header("X-Overflow");
    ASSERT_TRUE(submit_buffered_response(peers.server_, 0, response, std::time_t{1'700'000'000}));

    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.headers_.size(), 2U);
    EXPECT_EQ(client.headers_[0].status_->status(), ruvia::http_status::early_hints);
    EXPECT_EQ(client.headers_[0].fields_.size(), ruvia::max_http_header_fields);
    EXPECT_EQ(client.headers_[1].fields_.size(), ruvia::max_http_header_fields);
    EXPECT_EQ(client.headers_[1].field("content-length"), "5");
    EXPECT_EQ(client.data(0), "hello");
}

TEST(Ruvia, http3_field_sections_keep_interleaved_names_and_values_after_submission) {
    for (const std::size_t extra_fields : {std::size_t{0}, std::size_t{34}}) {
        http3_peers peers;
        http3_event_log request, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));

        std::vector<std::string> names{std::string(80, 'a'), "X-Small", std::string(64, 'b'), std::string(31, 'c') + "Z" + std::string(31, 'c'), "Z" + std::string(63, 'd'), std::string(64, 'e') + "Z"};
        std::vector<std::string> norm{std::string(80, 'a'), "x-small", std::string(64, 'b'), std::string(31, 'c') + "z" + std::string(31, 'c'), "z" + std::string(63, 'd'), std::string(64, 'e') + "z"};
        std::vector<std::string> values{"value-0", "value-1", "value-2", "value-3", "value-4", "value-5"};
        for (std::size_t i = 0; i < extra_fields; ++i) {
            names.push_back("X-Extra-" + std::to_string(i));
            norm.push_back("x-extra-" + std::to_string(i));
            values.push_back("value-extra-" + std::to_string(i));
        }
        const auto expected_values = values;
        std::vector<ruvia::http_header_view> fields;
        for (std::size_t i = 0; i < names.size(); ++i) {
            fields.emplace_back(names[i], values[i]);
        }
        ASSERT_TRUE(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints, fields)).has_value());
        ruvia::http_response response;
        for (const auto& f : fields) {
            response.header(f.name(), f.value());
        }
        response.header("Content-Type", "text/plain");
        response.header("Content-Length", "7");
        ASSERT_TRUE(peers.server_.submit_streaming_response_head(0, std::move(response), ruvia::http_response_trailer_intent::present, std::time_t{1'700'000'000}).has_value());
        ASSERT_EQ(peers.server_.submit_data(0, "payload").consumed_bytes_, 7U);
        ASSERT_EQ(peers.server_.finish_response(0, ruvia::validate_http_response_trailers(fields)), ruvia::http_finish_status::accepted);
        for (auto& n : names) {
            n.assign(n.size(), 'q');
        }
        for (auto& v : values) {
            v.assign(v.size(), 'r');
        }

        ASSERT_TRUE(peers.to_client(client));
        ASSERT_EQ(client.sequence_, "HHDE");
        EXPECT_EQ(client.data(0), "payload");
        ASSERT_NE(client.end(0), nullptr);
        EXPECT_EQ(client.headers_[0].status_->value(), 103);
        EXPECT_EQ(client.headers_[1].status_->value(), 200);
        EXPECT_EQ(client.headers_[1].field("content-length"), "7");
        for (std::size_t i = 0; i < norm.size(); ++i) {
            EXPECT_EQ(client.headers_[0].field(norm[i]), expected_values[i]);
            EXPECT_EQ(client.headers_[1].field(norm[i]), expected_values[i]);
            EXPECT_EQ(client.end(0)->field(norm[i]), expected_values[i]);
        }
    }
}

TEST(Ruvia, http3_bodyless_head_304_and_204_responses_end_without_data) {
    // 1. HEAD ends with head; further DATA/finish throw.
    {
        http3_peers peers;
        http3_event_log request, client;
        ASSERT_TRUE(peers.send_request(0, head_request_head, true, request));
        ruvia::http_response response;
        response.body("hello world");
        const auto plan = peers.server_.submit_response_head(0, response);
        ASSERT_TRUE(plan.has_value());
        EXPECT_FALSE(plan->send_body());
        EXPECT_EQ(plan->content_length(), 11U);
        EXPECT_THROW((void)peers.server_.submit_data(0, "x"), std::logic_error);
        EXPECT_THROW((void)peers.server_.finish_stream(0), std::logic_error);
        ASSERT_TRUE(peers.to_client([&](const ruvia::http3_event& ev) {
            client(ev);
            if (const auto* end = ev.message_end()) {
                EXPECT_EQ(end->content_semantics(), ruvia::http_message_content_semantics::metadata_only);
                EXPECT_TRUE(end->trailers().empty());
            }
        }));
        ASSERT_EQ(client.sequence_, "HE");
        EXPECT_TRUE(client.headers_[0].stream_ended_);
        EXPECT_EQ(client.content_lengths_.front().second, 11U);
    }
    // 2. 304 (with CL=8) and 204 (no CL) end cleanly while stream 0 streams body.
    {
        http3_peers peers;
        constexpr std::string_view etag = "\"original\"";
        const std::array validators{ruvia::http_header_view{"if-none-match", etag}};
        auto conditional = get_request_head;
        conditional.headers_ = validators;
        http3_event_log request, full, bodyless;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
        ASSERT_TRUE(peers.send_request(4, conditional, true, request));
        ASSERT_TRUE(peers.send_request(8, {.method_ = "DELETE", .authority_ = "example.test", .target_ = "/expired"}, true, request));

        ruvia::http_response orig;
        orig.header("etag", etag);
        orig.body("original");
        ASSERT_TRUE(peers.server_.submit_response_head(0, orig).has_value());
        ASSERT_EQ(peers.server_.submit_data(0, "ori").consumed_bytes_, 3U);
        ASSERT_TRUE(peers.to_client(full));
        EXPECT_EQ(full.data(0), "ori");

        ruvia::http_response not_mod, del;
        not_mod.status(ruvia::http_status::not_modified);
        not_mod.header("etag", etag);
        not_mod.header("content-length", "8");
        del.status(ruvia::http_status::no_content);
        EXPECT_TRUE(rejected_with(peers.server_.submit_response_head(8, not_mod), ruvia::http_response_head_error::invalid_message));
        ASSERT_TRUE(submit_buffered_response(peers.server_, 4, not_mod));
        ASSERT_TRUE(submit_buffered_response(peers.server_, 8, del));

        ASSERT_TRUE(peers.to_client([&](const ruvia::http3_event& ev) {
            bodyless(ev);
            if (const auto* h = ev.response_head()) {
                EXPECT_TRUE(h->stream_ended());
                EXPECT_EQ(h->head().received_status().value(), h->stream_id() == 4 ? 304 : 204);
                EXPECT_EQ(h->head().content_length(), h->stream_id() == 4 ? std::optional<std::uint64_t>{8} : std::nullopt);
            } else if (const auto* end = ev.message_end()) {
                EXPECT_EQ(end->content_semantics(), ruvia::http_message_content_semantics::metadata_only);
            }
        }));
        EXPECT_EQ(bodyless.header(4)->field("etag"), etag);
        EXPECT_FALSE(bodyless.header(8)->field("content-length"));
        EXPECT_TRUE(bodyless.body_.empty() && bodyless.ended(4) && bodyless.ended(8));

        ASSERT_EQ(peers.server_.submit_data(0, "ginal").consumed_bytes_, 5U);
        ASSERT_EQ(peers.server_.finish_stream(0), ruvia::http_finish_status::accepted);
        ASSERT_TRUE(peers.to_client(full));
        EXPECT_EQ(full.data(0), "original");
        EXPECT_TRUE(full.ended(0));
    }
}

TEST(Ruvia, http3_response_head_rejects_connection_specific_fields_and_content_length_mismatch) {
    http3_peers peers;
    http3_event_log request, client;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
    ASSERT_TRUE(peers.send_request(4, get_request_head, true, request));

    ruvia::http_response bad_conn;
    bad_conn.header("Connection", "close");
    bad_conn.body("obsolete");
    EXPECT_TRUE(rejected_with(peers.server_.submit_response_head(0, bad_conn), ruvia::http_response_head_error::invalid_message));
    ruvia::http_response bad_ka;
    bad_ka.header("Keep-Alive", "timeout=5");
    EXPECT_TRUE(rejected_with(peers.server_.submit_streaming_response_head(0, std::move(bad_ka)), ruvia::http_response_head_error::invalid_message));
    ruvia::http_response missing_allow;
    missing_allow.status(ruvia::http_status::method_not_allowed);
    EXPECT_TRUE(rejected_with(peers.server_.submit_streaming_response_head(0, std::move(missing_allow)), ruvia::http_response_head_error::invalid_message));
    ruvia::http_response partial;
    partial.status(ruvia::http_status::partial_content);
    EXPECT_TRUE(rejected_with(peers.server_.submit_response_head(0, partial), ruvia::http_response_head_error::invalid_message));
    partial.header("Content-Range", "bytes 4-5/6");
    partial.header("Content-Length", "3");
    EXPECT_TRUE(rejected_with(peers.server_.submit_streaming_response_head(0, std::move(partial)), ruvia::http_response_head_error::invalid_message));
    ruvia::http_response bad_etag;
    bad_etag.header("ETag", "not-quoted");
    EXPECT_TRUE(rejected_with(peers.server_.submit_response_head(0, bad_etag), ruvia::http_response_head_error::invalid_message));
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.headers_.empty());

    bad_conn.remove_header("Connection");
    bad_conn.body("hello");
    const auto retried = peers.server_.submit_response_head(0, bad_conn);
    ASSERT_TRUE(retried.has_value());
    EXPECT_EQ(retried->content_length(), 5U);
    ASSERT_TRUE(peers.server_.submit_response_head(4, bad_conn).has_value());

    EXPECT_EQ(peers.server_.submit_data(0, "hello!").status_, ruvia::http_data_submit_status::invalid_message);
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), 0U);
    ASSERT_EQ(peers.server_.submit_data(0, "hello").consumed_bytes_, 5U);
    EXPECT_EQ(peers.server_.submit_data(0, "!").status_, ruvia::http_data_submit_status::invalid_message);
    ASSERT_EQ(peers.server_.finish_stream(0), ruvia::http_finish_status::accepted);

    ASSERT_EQ(peers.server_.submit_data(4, "hel").consumed_bytes_, 3U);
    EXPECT_EQ(peers.server_.finish_stream(4), ruvia::http_finish_status::invalid_message);
    ASSERT_EQ(peers.server_.submit_data(4, "lo").consumed_bytes_, 2U);
    ASSERT_EQ(peers.server_.finish_stream(4), ruvia::http_finish_status::accepted);

    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.data(0), "hello");
    EXPECT_EQ(client.data(4), "hello");
    EXPECT_TRUE(client.ended(0) && client.ended(4));
    EXPECT_FALSE(peers.client_.connection_error());
}

TEST(Ruvia, http3_rejects_impossible_data_lengths_before_committing_either_head) {
    const ruvia::http3_settings settings{.max_stream_output_bytes_ = 1};
    http3_peers peers({.settings_ = settings}, {.settings_ = settings});
    constexpr auto max_stream_size = (std::uint64_t{1} << 62) - 1;
    // Each byte needs its own DATA frame, so even a third of the stream
    // limit leaves too little room for the mandatory HEADERS frame.
    for (const auto length : {max_stream_size, max_stream_size / 3}) {
        const auto content = ruvia::http_request_content_plan::known_length(length);
        EXPECT_EQ(peers.client_.submit_request_head(0, {.method_ = "POST", .authority_ = "example.test", .content_ = content}), ruvia::http_submit_status::invalid_message);
    }

    http3_event_log server, client;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    ASSERT_TRUE(peers.send_request(4, head_request_head, true, server));
    for (const auto length : {max_stream_size, max_stream_size / 3}) {
        ruvia::http_response response;
        response.header("Content-Length", std::to_string(length));
        EXPECT_TRUE(rejected_with(peers.server_.submit_streaming_response_head(0, std::move(response)), ruvia::http_response_head_error::invalid_message));
    }
    ASSERT_TRUE(submit_no_content_response(peers.server_, 0));

    // A HEAD response advertises representation metadata without DATA.
    ruvia::http_response metadata;
    metadata.header("Content-Length", std::to_string(max_stream_size));
    ASSERT_TRUE(peers.server_.submit_streaming_response_head(4, std::move(metadata)));
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.ended(0) && client.ended(4));
    const auto* head = client.header(4);
    ASSERT_NE(head, nullptr);
    EXPECT_EQ(head->field("content-length"), std::to_string(max_stream_size));
}

TEST(Ruvia, http3_data_length_budget_includes_interim_headers_after_delivery) {
    const ruvia::http3_settings settings{.max_stream_output_bytes_ = 1};
    http3_peers peers({.settings_ = settings}, {.settings_ = settings});
    http3_event_log server, client;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    const ruvia::http_interim_response_head hints(ruvia::http_status::early_hints);
    ASSERT_TRUE(peers.server_.submit_interim_response_head(0, hints));
    ASSERT_TRUE(peers.to_client(client));

    // Each DATA byte costs three wire bytes. Six bytes remain, enough for
    // the minimum final HEADERS alone, but not for both field sections.
    constexpr auto max_stream_size = (std::uint64_t{1} << 62) - 1;
    ruvia::http_response response;
    response.header("Content-Length", std::to_string((max_stream_size - 6) / 3));
    EXPECT_TRUE(rejected_with(peers.server_.submit_streaming_response_head(0, std::move(response)), ruvia::http_response_head_error::invalid_message));
    ASSERT_TRUE(submit_no_content_response(peers.server_, 0));
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.ended(0));
}

TEST(Ruvia, http3_data_length_budget_uses_the_best_representable_frame_size) {
    http3_peers peers({}, {.settings_ = {.max_stream_output_bytes_ = 64}});
    constexpr auto max_stream_size = (std::uint64_t{1} << 62) - 1;
    const auto submit = [&](std::uint64_t length) {
        return peers.client_.submit_request_head(0, {.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(length)});
    };
    // 64-byte DATA requires three framing bytes. Even the best alternative
    // (63 bytes plus two framing bytes) has to leave room for HEADERS.
    constexpr auto full_frames = max_stream_size / 65;
    EXPECT_EQ(submit(full_frames * 63 + 32), ruvia::http_submit_status::invalid_message);
    EXPECT_EQ(submit((full_frames - 4) * 63), ruvia::http_submit_status::accepted);
}

TEST(Ruvia, http3_data_length_budget_requires_a_whole_final_frame_header) {
    // Four pseudo-fields and Content-Length cost at least nine bytes with
    // the QPACK prefix and HEADERS framing.
    constexpr auto available = (std::uint64_t{1} << 62) - 1 - 9;
    const auto reject = [](std::size_t limit, std::uint64_t length) {
        http3_peers peers({}, {.settings_ = {.max_stream_output_bytes_ = limit}});
        EXPECT_EQ(peers.client_.submit_request_head(0, {.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(length)}), ruvia::http_submit_status::invalid_message);
        EXPECT_EQ(peers.client_.submit_request_head(0, get_request_head), ruvia::http_submit_status::accepted);
    };
    // Only one framing byte remains after the full two-byte DATA frames.
    reject(2, (available / 4) * 2 + 1);
    // Two framing bytes can carry at most 63 more bytes. Spending them to
    // widen an earlier frame to 16384 gains just one payload byte instead.
    reject(16384, available - (available / 16386) * 3 - 2);
}

TEST(Ruvia, http3_streaming_response_trailers_and_interleaved_content_digest) {
    http3_peers peers;
    constexpr std::array te{ruvia::http_header_view{"TE", "trailers"}};
    auto te_req = get_request_head;
    te_req.headers_ = te;
    http3_event_log server, client;
    ASSERT_TRUE(peers.send_request(0, te_req, true, server));
    ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));

    ruvia::http_response streaming;
    streaming.header("Content-Type", "text/plain");
    streaming.header("Content-Length", "6");
    streaming.header("Trailer", "Content-Digest");
    const auto sub = peers.server_.submit_streaming_response_head(0, std::move(streaming), ruvia::http_response_trailer_intent::present);
    ASSERT_TRUE(sub.has_value());
    EXPECT_TRUE(std::holds_alternative<ruvia::http_multiplexed_frames>(sub->framing()));
    EXPECT_TRUE(sub->trailers_available());
    EXPECT_EQ(sub->head_disposition(), ruvia::http_response_stream_head_disposition::body_open);
    ASSERT_EQ(peers.server_.submit_data(0, "abc").consumed_bytes_, 3U);
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "HD");
    EXPECT_EQ(client.headers_[0].field("trailer"), "Content-Digest");

    ruvia::http_response side;
    side.body("side");
    ASSERT_TRUE(submit_buffered_response(peers.server_, 4, side));
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "HDHDE");
    EXPECT_EQ(client.data(4), "side");
    EXPECT_TRUE(client.end(4)->trailers_.empty());
    EXPECT_FALSE(client.ended(0));

    constexpr std::string_view digest = "sha-256=:vvV+x/U6bUC+tkCngKY5yDvCmsipgW8fxsXG3Nk8RyE=:";
    constexpr std::array fields{ruvia::http_header_view{"Content-Digest", digest}};
    const auto trailers = ruvia::validate_http_response_trailers(fields);
    EXPECT_EQ(peers.server_.finish_response(0, trailers), ruvia::http_finish_status::invalid_message);
    ASSERT_EQ(peers.server_.submit_data(0, "def").consumed_bytes_, 3U);
    ASSERT_EQ(peers.server_.finish_response(0, trailers), ruvia::http_finish_status::accepted);
    EXPECT_THROW((void)peers.server_.submit_data(0, "late"), std::logic_error);

    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "HDHDEDE");
    EXPECT_EQ(client.data(0), "abcdef");
    EXPECT_EQ(client.end(0)->field("content-digest"), digest);
    EXPECT_TRUE(client.transport_actions_.empty());
    EXPECT_FALSE(peers.client_.connection_error());
}

TEST(Ruvia, http3_interim_response_ordering_peer_limit_and_stop_sending) {
    // 1. 103 precedes 200; interim after final is invalid_state; oversized 1xx is invalid_message.
    {
        http3_peers peers({}, {.settings_ = {.max_field_section_size_ = 256}});
        http3_event_log req, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, req));
        const auto large = "</" + std::string(512, 'x') + ">; rel=preload";
        const std::array oversized{ruvia::http_header_view{"link", large}};
        EXPECT_TRUE(rejected_with(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints, oversized)), ruvia::http_response_head_error::invalid_message));

        const std::array invalid{ruvia::http_header_view{"www-authenticate", "Negotiate abc=="}, ruvia::http_header_view{"www-authenticate", "nonce=x"}};
        EXPECT_TRUE(rejected_with(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints, invalid)), ruvia::http_response_head_error::invalid_message));
        const std::array links{ruvia::http_header_view{"Link", "</style.css>; rel=preload; as=style"}};
        const ruvia::http_interim_response_head hints(ruvia::http_status::early_hints, links);
        ASSERT_TRUE(peers.server_.submit_interim_response_head(0, hints).has_value());
        ruvia::http_response resp;
        resp.body("page");
        ASSERT_TRUE(submit_buffered_response(peers.server_, 0, resp));
        EXPECT_TRUE(rejected_with(peers.server_.submit_interim_response_head(0, hints), ruvia::http_response_head_error::invalid_state));

        ASSERT_TRUE(peers.to_client(client));
        ASSERT_EQ(client.sequence_, "HHDE");
        EXPECT_EQ(client.headers_[0].status_->value(), 103);
        EXPECT_EQ(client.headers_[0].field("link"), "</style.css>; rel=preload; as=style");
        EXPECT_EQ(client.headers_[1].status_->value(), 200);
        EXPECT_EQ(client.data(0), "page");
    }
    // 2. Peer STOP_SENDING closes interim submission without harming sibling stream.
    {
        http3_peers peers;
        http3_event_log req, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, req));
        ASSERT_EQ(peers.client_.shutdown_stream_read(0), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.server_.shutdown_stream_write(0, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
        const auto stop = peers.server_.next_event();
        ASSERT_TRUE(stop && stop->transport_action() && stop->transport_action()->action() == ruvia::http3_transport_action::stop_sending);
        EXPECT_TRUE(rejected_with(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints)), ruvia::http_response_head_error::closed));

        ASSERT_TRUE(peers.send_request(4, get_request_head, true, req));
        ASSERT_TRUE(submit_no_content_response(peers.server_, 4).has_value());
        ASSERT_TRUE(peers.to_client(client));
        ASSERT_EQ(client.sequence_, "HE");
        EXPECT_EQ(client.headers_[0].stream_id_, 4U);
    }
}

TEST(Ruvia, http3_early_complete_response_survives_stop_sending_for_request) {
    http3_peers peers;
    http3_event_log request, response;
    ASSERT_TRUE(peers.send_request(0, {.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming(6)}, false, request));
    ASSERT_EQ(peers.client_.submit_data(0, "abc").consumed_bytes_, 3U);
    std::vector<http3_withheld_acknowledgement> withheld;
    ASSERT_TRUE(relay_http3(peers.client_, peers.server_, request, peers.timestamp_, &withheld));
    ASSERT_EQ(peers.client_.submit_data(0, "def").consumed_bytes_, 3U);
    ASSERT_EQ(peers.server_.shutdown_stream_read(0), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.client_.shutdown_stream_write(0, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::accepted);
    EXPECT_EQ(peers.client_.unacknowledged_data_bytes(0), 3U);
    ASSERT_TRUE(acknowledge_http3(peers.client_, withheld));
    EXPECT_EQ(peers.client_.unacknowledged_data_bytes(0), 0U);

    drain_events(peers.client_, response);
    EXPECT_EQ(response.sequence_, "T");
    ruvia::http_response head;
    head.status(ruvia::http_status::no_content);
    ASSERT_TRUE(submit_buffered_response(peers.server_, 0, head));
    ASSERT_TRUE(peers.to_client(response));
    ASSERT_EQ(response.sequence_, "THE");
    EXPECT_EQ(response.headers_.front().status_->value(), 204);
    EXPECT_TRUE(response.headers_.front().stream_ended_);
}

TEST(Ruvia, http3_submit_data_is_bounded_by_unacknowledged_output) {
    http3_peers peers({.settings_ = {.max_stream_output_bytes_ = 8}});
    http3_event_log request, client;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
    ASSERT_TRUE(peers.server_.submit_streaming_response_head(0, ruvia::http_response{}).has_value());

    constexpr std::string_view payload = "abcdefghijklmnopqrst";
    EXPECT_THROW((void)peers.server_.submit_data(0, payload, static_cast<ruvia::http_stream_end>(2)), std::invalid_argument);
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), 0U);
    const auto first = peers.server_.submit_data(0, payload);
    EXPECT_EQ(first.status_, ruvia::http_data_submit_status::backpressured);
    EXPECT_EQ(first.consumed_bytes_, 8U);
    EXPECT_EQ(peers.server_.submit_data(0, payload.substr(8)).consumed_bytes_, 0U);
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), 8U);

    std::vector<http3_withheld_acknowledgement> withheld;
    ASSERT_TRUE(peers.to_client(client, &withheld));
    EXPECT_EQ(client.data(0), payload.substr(0, 8));
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), 8U);
    EXPECT_EQ(peers.server_.submit_data(0, payload.substr(8)).status_, ruvia::http_data_submit_status::backpressured);

    ASSERT_TRUE(acknowledge_http3(peers.server_, withheld));
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), 0U);
    EXPECT_EQ(peers.server_.submit_data(0, payload.substr(8)).consumed_bytes_, 8U);
    ASSERT_TRUE(peers.to_client(client));
    const auto third = peers.server_.submit_data(0, payload.substr(16));
    EXPECT_EQ(third.status_, ruvia::http_data_submit_status::complete);
    EXPECT_EQ(third.consumed_bytes_, 4U);
    ASSERT_EQ(peers.server_.finish_stream(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.data(0), payload);
    EXPECT_TRUE(client.ended(0));
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), 0U);
}

TEST(Ruvia, http3_owned_data_preserves_unconsumed_input_for_retry) {
    http3_peers peers({.settings_ = {.max_stream_output_bytes_ = 16}});
    http3_event_log request, client;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
    ASSERT_TRUE(peers.server_.submit_streaming_response_head(0, ruvia::http_response{}).has_value());

    constexpr std::string_view payload = "0123456789abcdefghijklmnopqrstuv";
    std::string text(payload);
    EXPECT_THROW((void)peers.server_.submit_data(4, std::move(text), static_cast<ruvia::http_stream_end>(2)), std::invalid_argument);
    ASSERT_EQ(text, payload);
    const auto first = peers.server_.submit_data(0, std::move(text), ruvia::http_stream_end::end_stream);
    ASSERT_EQ(first.status_, ruvia::http_data_submit_status::backpressured);
    ASSERT_EQ(first.consumed_bytes_, 16U);
    ASSERT_EQ(text, payload);

    const auto suffix = ruvia::as_bytes(std::string_view(text).substr(first.consumed_bytes_));
    std::vector<std::byte> tail(suffix.begin(), suffix.end());
    const auto stalled = peers.server_.submit_data(0, std::move(tail), ruvia::http_stream_end::end_stream);
    ASSERT_EQ(stalled.status_, ruvia::http_data_submit_status::backpressured);
    ASSERT_EQ(stalled.consumed_bytes_, 0U);
    ASSERT_EQ(ruvia::as_chars(tail), payload.substr(first.consumed_bytes_));
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(peers.server_.submit_data(0, std::move(tail), ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.data(0), payload);
    EXPECT_TRUE(client.ended(0));
}

TEST(Ruvia, http3_shared_response_slices_stay_pinned_until_ack_not_just_fin) {
    http3_peers peers({.settings_ = {.max_stream_output_bytes_ = 128}}, {.settings_ = {.qpack_max_dtable_capacity_ = 0}});
    http3_event_log request, client;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
    auto owner = std::make_shared<const std::string>(256, 'x');
    const std::weak_ptr<const std::string> cached = owner;
    const auto* address = reinterpret_cast<const std::byte*>(owner->data());
    {
        ruvia::http_response response;
        response.body(std::move(owner));
        ASSERT_TRUE(peers.server_.submit_response_head(0, response).has_value());
        ASSERT_TRUE(peers.to_client(client));
        const auto body = std::move(response).take_body_bytes();
        ASSERT_NE(body.shared(), nullptr);
        ASSERT_FALSE(cached.expired());
        for (std::size_t offset : {0U, 128U}) {
            const auto end = offset == 0 ? ruvia::http_stream_end::keep_open : ruvia::http_stream_end::end_stream;
            ASSERT_EQ(peers.server_.submit_data(0, ruvia::outbound_bytes(body.shared()->slice(offset, 128)), end).consumed_bytes_, 128U);
            ruvia::http3_stream_output output;
            ASSERT_EQ(peers.server_.peek_output(1024, output).status_, ruvia::http3_transport_status::accepted);
            ASSERT_EQ(output.stream_id_, 0U);
            ASSERT_GT(output.buffer_count_, 0U);
            EXPECT_EQ(output.buffers_[output.buffer_count_ - 1].data(), address + offset);
            EXPECT_FALSE(peers.server_.output_flushed(0));
            if (offset == 0) {
                ASSERT_TRUE(peers.to_client(client));
            }
        }
    }
    std::vector<http3_withheld_acknowledgement> withheld;
    ASSERT_TRUE(peers.to_client(client, &withheld));
    EXPECT_TRUE(client.ended(0) && peers.server_.output_flushed(0));
    EXPECT_EQ(client.data(0), std::string(256, 'x'));
    EXPECT_FALSE(cached.expired());
    ASSERT_TRUE(acknowledge_http3(peers.server_, withheld));
    EXPECT_TRUE(cached.expired());
}

TEST(Ruvia, http3_appending_during_an_output_offer_preserves_the_borrow_and_fin) {
    http3_peers peers;
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
    auto& client = peers.client_;
    const std::string prefix(80, 'a'), middle(256, 'b'), tail(4096, 'e');
    ASSERT_EQ(client.submit_data(0, "abc").consumed_bytes_, 3U);
    ASSERT_EQ(client.submit_data(0, prefix).consumed_bytes_, prefix.size());
    ruvia::http3_stream_output offer;
    ASSERT_EQ(client.peek_output(1024, offer).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(offer.stream_id_, 0U);
    ASSERT_FALSE(offer.fin_);

    ASSERT_EQ(client.submit_data(0, middle).consumed_bytes_, middle.size());
    ASSERT_EQ(client.submit_data(0, std::string("c\0d", 3)).consumed_bytes_, 3U);
    for (std::size_t off = 0; off < tail.size(); off += 16) {
        ASSERT_EQ(client.submit_data(0, std::string_view(tail).substr(off, 16), off + 16 == tail.size() ? ruvia::http_stream_end::end_stream : ruvia::http_stream_end::keep_open).consumed_bytes_, 16U);
    }

    const auto offered = offer.byte_size();
    ASSERT_EQ(client.commit_output(0, offered), ruvia::http3_transport_status::accepted);
    for (std::size_t i = 0; i < offer.buffer_count_; ++i) {
        ASSERT_EQ(receive_http3_wire(peers.server_, 0, ruvia::as_chars(offer.buffers_[i]), false, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
    }
    ASSERT_EQ(client.acknowledge_output(0, offered), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(relay_http3(client, peers.server_, server, peers.timestamp_, nullptr, 97));
    EXPECT_EQ(server.data(0), "abc" + prefix + middle + std::string("c\0d", 3) + tail);
    EXPECT_TRUE(server.ended(0));
    EXPECT_EQ(client.unacknowledged_data_bytes(0), 0U);
}

TEST(Ruvia, http3_partial_and_rolling_acks_preserve_pinned_chunks_across_write_reset) {
    // 1. Partial ACK leaves 2 bytes in flight while queuing more chunks.
    {
        http3_peers peers({}, {.settings_ = {.max_stream_output_bytes_ = 8}});
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
        std::string prefix("a\0b", 3);
        ASSERT_EQ(peers.client_.submit_data(0, prefix).consumed_bytes_, 3U);
        prefix = "xxx";
        ASSERT_EQ(peers.client_.submit_data(0, ruvia::outbound_bytes("cd")).consumed_bytes_, 2U);
        const auto suffix = ruvia::as_bytes("efg");
        ASSERT_EQ(peers.client_.submit_data(0, std::vector<std::byte>(suffix.begin(), suffix.end())).consumed_bytes_, 3U);
        std::vector<http3_withheld_acknowledgement> withheld;
        ASSERT_TRUE(relay_http3(peers.client_, peers.server_, server, peers.timestamp_, &withheld));
        ASSERT_EQ(server.data(0), std::string("a\0bcdefg", 8));
        std::size_t wire_bytes = 0;
        for (const auto& ack : withheld) {
            wire_bytes += ack.bytes_;
        }
        ASSERT_EQ(peers.client_.acknowledge_output(0, wire_bytes - 2), ruvia::http3_transport_status::accepted);
        EXPECT_EQ(peers.client_.available_output_bytes(0), 6U);
        ASSERT_EQ(peers.client_.submit_data(0, "hij").consumed_bytes_, 3U);
        ASSERT_EQ(peers.client_.acknowledge_output(0, 2), ruvia::http3_transport_status::accepted);
        withheld.clear();
        ASSERT_TRUE(relay_http3(peers.client_, peers.server_, server, peers.timestamp_, &withheld));
        EXPECT_EQ(server.data(0), std::string("a\0bcdefghij", 11));
        ASSERT_EQ(peers.client_.submit_data(0, "kl").consumed_bytes_, 2U);
        ASSERT_EQ(peers.client_.shutdown_stream_write(0), ruvia::http3_transport_status::accepted);
        EXPECT_EQ(peers.client_.unacknowledged_data_bytes(0), 3U);
        ASSERT_TRUE(acknowledge_http3(peers.client_, withheld));
        EXPECT_EQ(peers.client_.unacknowledged_data_bytes(0), 0U);
    }
    // 2. Rolling ACKs across 64 rounds + backlog reset.
    {
        http3_peers peers;
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
        auto& client = peers.client_;
        std::vector<http3_withheld_acknowledgement> in_flight;
        std::string expected;
        constexpr unsigned burst = 64;
        for (unsigned round = 0; round <= burst; ++round) {
            const auto count = round == burst ? burst : 1U;
            for (unsigned i = 0; i < count; ++i) {
                const auto val = static_cast<unsigned char>(expected.size());
                expected.push_back(static_cast<char>(val));
                ASSERT_EQ(client.submit_data(0, std::vector<std::byte>{std::byte{val}}).consumed_bytes_, 1U);
            }
            std::vector<http3_withheld_acknowledgement> next;
            ASSERT_TRUE(relay_http3(client, peers.server_, server, peers.timestamp_, &next));
            ASSERT_TRUE(acknowledge_http3(client, in_flight));
            in_flight = std::move(next);
            ASSERT_EQ(client.unacknowledged_data_bytes(0), count);
        }
        EXPECT_EQ(server.data(0), expected);
        for (unsigned i = 0; i < burst; ++i) {
            ASSERT_EQ(client.submit_data(0, std::string(64, 'x')).consumed_bytes_, 64U);
        }
        ASSERT_EQ(client.shutdown_stream_write(0), ruvia::http3_transport_status::accepted);
        EXPECT_EQ(client.unacknowledged_data_bytes(0), burst);
        ASSERT_TRUE(acknowledge_http3(client, in_flight));
        EXPECT_EQ(client.unacknowledged_data_bytes(0), 0U);
    }
}

TEST(Ruvia, http3_transport_backpressure_preserves_data_trailers_and_fin) {
    http3_peers peers({.settings_ = {.max_stream_output_bytes_ = 4}}, {.settings_ = {.qpack_max_dtable_capacity_ = 0}});
    constexpr std::array te{ruvia::http_header_view{"TE", "trailers"}};
    auto req = get_request_head;
    req.headers_ = te;
    http3_event_log server, client;
    ASSERT_TRUE(peers.send_request(0, req, true, server));
    ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));

    ruvia::http_response resp;
    resp.header("Content-Length", "8");
    resp.header("Trailer", "ETag");
    ASSERT_TRUE(peers.server_.submit_streaming_response_head(0, std::move(resp), ruvia::http_response_trailer_intent::present).has_value());
    ASSERT_EQ(peers.server_.submit_data(0, "abcdefgh").consumed_bytes_, 4U);
    std::vector<http3_withheld_acknowledgement> withheld;
    ASSERT_TRUE(peers.to_client(client, &withheld));
    EXPECT_EQ(client.data(0), "abcd");
    ASSERT_TRUE(acknowledge_http3(peers.server_, withheld));
    withheld.clear();

    ASSERT_EQ(peers.server_.block_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.submit_data(0, "efgh").consumed_bytes_, 4U);
    ASSERT_TRUE(peers.to_client(client, &withheld));
    EXPECT_EQ(client.data(0), "abcd");
    ASSERT_EQ(peers.server_.unblock_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_client(client, &withheld));
    EXPECT_EQ(client.data(0), "abcdefgh");

    constexpr std::array fields{ruvia::http_header_view{"ETag", "\"result\""}};
    ASSERT_EQ(peers.server_.block_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.finish_response(0, ruvia::validate_http_response_trailers(fields)), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(submit_no_content_response(peers.server_, 4).has_value());
    ASSERT_TRUE(peers.to_client(client, &withheld));
    EXPECT_TRUE(client.ended(4) && !client.ended(0));

    ASSERT_EQ(peers.server_.unblock_stream(0), ruvia::http3_transport_status::accepted);
    ruvia::http3_stream_output out;
    ASSERT_EQ(peers.server_.peek_output(64 * 1024, out).status_, ruvia::http3_transport_status::accepted);
    ASSERT_GT(out.byte_size(), 1U);
    const auto b0 = out.buffers_.front().first(1);
    ASSERT_EQ(peers.server_.commit_output(0, 1), ruvia::http3_transport_status::accepted);
    withheld.push_back({0, 1});
    ASSERT_EQ(peers.client_.read_stream(0, b0, ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(peers.client_.next_event());
    ASSERT_EQ(peers.server_.block_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_client(client, &withheld));
    EXPECT_FALSE(client.ended(0));
    ASSERT_EQ(peers.server_.unblock_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_client(client, &withheld));
    EXPECT_EQ(client.end(0)->field("etag"), "\"result\"");
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), 4U);
    ASSERT_TRUE(acknowledge_http3(peers.server_, withheld));
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), 0U);
}

TEST(Ruvia, http3_connect_response_has_no_content_framing_and_preserves_half_close) {
    http3_peers peers;
    http3_event_log server, client;
    ASSERT_EQ(peers.client_.submit_request_head(0, {.method_ = "CONNECT", .authority_ = "echo.test:443"}), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    ruvia::http_response bad, ok;
    bad.header("content-length", "0");
    EXPECT_TRUE(rejected_with(peers.server_.submit_connect_response_head(0, bad), ruvia::http_response_head_error::invalid_message));
    bad.remove_header("content-length");
    bad.status(ruvia::http_status::partial_content);
    EXPECT_TRUE(rejected_with(peers.server_.submit_connect_response_head(0, bad), ruvia::http_response_head_error::invalid_message));
    ASSERT_TRUE(peers.server_.submit_connect_response_head(0, ok).has_value());
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_FALSE(client.headers_[0].stream_ended_ || client.headers_[0].field("content-length") || client.headers_[0].field("transfer-encoding"));
    constexpr std::array trailers{ruvia::http_header_view{"ETag", "\"tunnel\""}};
    EXPECT_THROW((void)peers.client_.finish_request(0, trailers), std::logic_error);
    EXPECT_THROW((void)peers.server_.finish_response(0, ruvia::validate_http_response_trailers(trailers)), std::logic_error);
    ASSERT_EQ(peers.client_.submit_data(0, "request").consumed_bytes_, 7U);
    ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(0), "request");
    EXPECT_TRUE(server.tunnel_ended(0));
    ASSERT_EQ(peers.server_.submit_data(0, "reply").consumed_bytes_, 5U);
    ASSERT_EQ(peers.server_.finish_stream(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.data(0), "reply");
    EXPECT_TRUE(client.tunnel_ended(0));
}

TEST(Ruvia, http3_websocket_extended_connect_budget_and_round_trip) {
    // 1. Exact RFC 9114 §4.2.2 field section budget on WebSocket 200.
    {
        http3_peers peers({.enable_connect_protocol_ = true});
        ASSERT_TRUE(peers.exchange_settings());
        constexpr std::array fields{ruvia::http_header_view{"sec-websocket-version", "13"}};
        const auto head = peers.deliver_request_head(0, {.method_ = "CONNECT", .protocol_ = "websocket", .authority_ = "example.test", .target_ = "/ws", .headers_ = fields});
        ASSERT_TRUE(head.has_value());
        const auto req = head->build_request();
        const auto val = peers.server_.validate_websocket_handshake(0, req);
        ASSERT_TRUE(val.has_value());
        constexpr std::string_view name = "x-budget";
        constexpr std::string_view date = "Sun, 06 Nov 1994 08:49:37 GMT";
        constexpr auto exact_size = ruvia::max_http_header_bytes - name.size() - std::string_view(":status").size() - std::string_view("200").size() - std::string_view("date").size() - date.size() - 3U * 32U;
        const std::string value(exact_size + 1, 'a');
        const std::array over{ruvia::http_header_view{name, value}};
        EXPECT_TRUE(rejected_with(peers.server_.submit_websocket_handshake(0, req, val, {.response_headers_ = over}, 0), ruvia::http_response_head_error::invalid_message));
        const std::array invalid{ruvia::http_header_view{"proxy-authenticate", "Basic realm=x, REALM=y"}};
        EXPECT_THROW((void)peers.server_.submit_websocket_handshake(0, req, val, {.response_headers_ = invalid}, 0), std::invalid_argument);
        const std::array fits{ruvia::http_header_view{name, std::string_view(value.data(), exact_size)}, ruvia::http_header_view{"Date", date}};
        ASSERT_TRUE(peers.server_.submit_websocket_handshake(0, req, val, {.response_headers_ = fits}, 0).has_value());
        http3_event_log client;
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_EQ(client.headers_[0].status_->value(), 200);
        EXPECT_FALSE(client.headers_[0].field("content-length") || client.headers_[0].field("sec-websocket-accept"));
        EXPECT_EQ(client.headers_[0].field(name), std::string_view(value.data(), exact_size));
        EXPECT_EQ(client.headers_[0].field("date"), date);
    }
    // 2. Client negotiation convenience API round-trips subprotocol & tunnel close.
    {
        http3_peers peers({.enable_connect_protocol_ = true});
        constexpr std::array<std::string_view, 1> subprotocols{"chat.v1"};
        const ruvia::websocket_client_negotiation neg({.subprotocols_ = subprotocols});
        EXPECT_EQ(peers.client_.submit_websocket_request_head(0, neg, "https", "example.test", "/ws"), ruvia::http_submit_status::peer_settings_pending);
        ASSERT_TRUE(peers.exchange_settings());
        std::array<ruvia::http_header_view, 40> fields;
        fields.fill({"X-Note", "note"});
        fields.front() = {"User-Agent", "client"};
        for (const std::string_view protocol : {"chat.v1", "chat.v2"}) {
            fields.back() = {"Sec-WebSocket-Protocol", protocol};
            EXPECT_EQ(peers.client_.submit_websocket_request_head(0, neg, "https", "example.test", "/ws", fields), ruvia::http_submit_status::invalid_message);
        }
        std::string name = "X-Trace", value = "request";
        fields.back() = {name, value};
        ASSERT_EQ(peers.client_.submit_websocket_request_head(0, neg, "https", "example.test", "/ws", fields), ruvia::http_submit_status::accepted);
        name[0] = 'Y';
        value[0] = 'X';
        std::optional<ruvia::http_stream_request_head_event> head;
        ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& ev) {
            if (auto* h = ev.request_head()) {
                head.emplace(std::move(*h));
            }
        }));
        ASSERT_TRUE(head.has_value());
        const auto req = head->build_request();
        EXPECT_EQ(req.header("user-agent"), "client");
        EXPECT_EQ(req.header("x-trace"), "request");
        const auto val = peers.server_.validate_websocket_handshake(0, req);
        ASSERT_TRUE(peers.server_.submit_websocket_handshake(0, req, val, {.supported_subprotocols_ = subprotocols}).has_value());
        bool validated = false;
        ASSERT_TRUE(peers.to_client([&](ruvia::http3_event& ev) {
            if (const auto* r = ev.response_head()) {
                const auto sel = ruvia::validate_extended_connect_websocket_client_response(neg, r->head(), r->stream_ended() ? ruvia::http_stream_end::end_stream : ruvia::http_stream_end::keep_open);
                validated = sel && sel->selected_subprotocol_ == "chat.v1";
            }
        }));
        EXPECT_TRUE(validated);
        http3_event_log server, client;
        ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
        ASSERT_TRUE(peers.to_server(server));
        EXPECT_TRUE(server.tunnel_ended(0));
        ASSERT_EQ(peers.server_.submit_data(0, "reply", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_EQ(client.data(0), "reply");
        EXPECT_TRUE(client.tunnel_ended(0));
    }
}

TEST(Ruvia, http3_websocket_acceptance_queues_fin_after_optimistic_close_data) {
    http3_peers peers({.enable_connect_protocol_ = true});
    ASSERT_TRUE(peers.exchange_settings());
    constexpr std::string_view close_frame("\x88\x82\x00\x00\x00\x00\x03\xe8", 8);
    const auto wire = wire_headers({{":method", "CONNECT"}, {":protocol", "websocket"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/ws"}, {"sec-websocket-version", "13"}}) + wire_data(close_frame);
    ASSERT_EQ(peers.server_.read_stream(0, ruvia::as_bytes(wire), ruvia::http_stream_end::end_stream, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
    const auto event = peers.server_.next_event();
    ASSERT_TRUE(event && event->request_head());
    const auto request = event->request_head()->build_request();
    const auto validation = peers.server_.validate_websocket_handshake(0, request);
    ASSERT_TRUE(validation);
    ASSERT_TRUE(peers.server_.submit_websocket_handshake(0, request, validation));
    http3_event_log log;
    drain_events(peers.server_, log);
    EXPECT_EQ(log.sequence_, "DE");
    EXPECT_EQ(log.data(0), close_frame);
    EXPECT_TRUE(log.tunnel_ended(0));
}

TEST(Ruvia, http3_websocket_bootstrap_rejects_bare_fin_reset_stop_or_an_answered_request) {
    enum class cause_t : std::uint8_t { fin_with_head,
        fin_after_head,
        receive_reset,
        send_stop,
        send_stop_before_head,
        rejected };
    for (const auto cause : {cause_t::fin_with_head, cause_t::fin_after_head, cause_t::receive_reset, cause_t::send_stop, cause_t::send_stop_before_head, cause_t::rejected}) {
        http3_peers peers({.enable_connect_protocol_ = true});
        ASSERT_TRUE(peers.exchange_settings());
        const ruvia::websocket_client_negotiation neg(ruvia::websocket_client_negotiation_config_view{});
        ASSERT_EQ(peers.client_.submit_websocket_request_head(0, neg, "https", "example.test", "/ws"), ruvia::http_submit_status::accepted);
        if (cause == cause_t::fin_with_head) {
            ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
        } else if (cause == cause_t::send_stop_before_head) {
            ASSERT_EQ(peers.server_.shutdown_stream_write(0, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::accepted);
            ASSERT_TRUE(peers.server_.next_event().has_value());
        }
        std::optional<ruvia::http_stream_request_head_event> head;
        ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& ev) {
            if (auto* h = ev.request_head()) {
                head.emplace(std::move(*h));
            }
        }));
        const auto req = head->build_request();
        const auto val = peers.server_.validate_websocket_handshake(0, req);
        ASSERT_EQ(val.has_value(), cause != cause_t::fin_with_head && cause != cause_t::send_stop_before_head);
        if (cause == cause_t::fin_after_head) {
            http3_event_log sink;
            ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
            ASSERT_TRUE(peers.to_server(sink));
        } else if (cause == cause_t::receive_reset) {
            ASSERT_EQ(peers.server_.shutdown_stream_read(0, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::accepted);
        } else if (cause == cause_t::send_stop) {
            ASSERT_EQ(peers.server_.shutdown_stream_write(0, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::accepted);
        } else if (cause == cause_t::rejected) {
            ruvia::http_response r;
            r.status(ruvia::http_status::forbidden);
            ASSERT_TRUE(submit_buffered_response(peers.server_, 0, r));
        }
        EXPECT_EQ(peers.server_.validate_websocket_handshake(0, req), tl::unexpected(ruvia::websocket_handshake_error::invalid_request));
        EXPECT_TRUE(rejected_with(peers.server_.submit_websocket_handshake(0, req, val), cause == cause_t::send_stop || cause == cause_t::send_stop_before_head ? ruvia::http_response_head_error::closed : ruvia::http_response_head_error::invalid_state));
    }
}

TEST(Ruvia, http3_client_response_status_and_invalid_head_validation) {
    // 1. 600..999 map to internal_server_error while preserving raw code.
    for (const auto [digits, code] : std::array<std::pair<std::string_view, unsigned>, 2>{{{"600", 600U}, {"999", 999U}}}) {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        const auto wire = wire_headers({{":status", digits}, {"content-length", "3"}}) + wire_data("err");
        ASSERT_EQ(receive_http3_wire_response(peers, 0, wire, true, client).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(client.headers_.size(), 1U);
        EXPECT_EQ(client.headers_[0].status_->value(), code);
        EXPECT_EQ(client.headers_[0].status_->status(), ruvia::http_status::internal_server_error);
        EXPECT_EQ(client.data(0), "err");
        EXPECT_TRUE(client.ended(0) && client.transport_actions_.empty());
    }
    // 2. Invalid response heads (including official nghttp3 000..099 rejection).
    const std::vector<std::vector<http3_wire_field>> invalid_heads{
        {{":status", "000"}},
        {{":status", "099"}},
        {{":status", "101"}},
        {{":status", "20"}},
        {{":status", "2x0"}},
        {{":status", " 200"}},
        {{"x-before", "value"}, {":status", "200"}},
        {{":status", "200"}, {":status", "204"}},
        {{":method", "GET"}, {":status", "200"}},
        {{"x-no-status", "value"}},
        {{":status", "200"}, {"connection", "close"}},
        {{":status", "200"}, {"transfer-encoding", "chunked"}},
        {{":status", "200"}, {"content-length", "bad"}},
        {{":status", "200"}, {"content-length", "2"}, {"content-length", "3"}},
    };
    for (std::size_t i = 0; i < invalid_heads.size(); ++i) {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        const auto res = receive_http3_wire_response(peers, 0, wire_headers(invalid_heads[i]), true, client);
        EXPECT_TRUE(client.headers_.empty() && !client.ended(0)) << i;
        EXPECT_TRUE(rejected_http3_message(res, peers.client_, client, 0, true)) << i;
    }
    // 3. Short & excess Content-Length rejected without completion.
    for (const std::string_view declared : {"2", "4"}) {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        ASSERT_EQ(receive_http3_wire_response(peers, 0, wire_headers({{":status", "200"}, {"content-length", declared}}), false, client).status_, ruvia::http3_transport_status::accepted);
        const auto res = receive_http3_wire_response(peers, 0, wire_data("abc"), true, client);
        EXPECT_FALSE(client.ended(0));
        EXPECT_TRUE(rejected_http3_message(res, peers.client_, client, 0, true));
    }
    // 4. Core response-specific validation (TE: trailers) resets only stream 0.
    {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));
        ASSERT_EQ(receive_http3_wire_response(peers, 0, wire_headers({{":status", "200"}, {"te", "trailers"}}), true, client).status_, ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(has_local_message_error(client, 0, true) && client.headers_.empty() && !peers.client_.connection_error());
        ASSERT_EQ(receive_http3_wire_response(peers, 4, wire_headers({{":status", "200"}, {"content-length", "2"}}) + wire_data("ok"), true, client).status_, ruvia::http3_transport_status::accepted);
        EXPECT_EQ(client.data(4), "ok");
        EXPECT_TRUE(client.ended(4));
    }
}

TEST(Ruvia, http3_discarded_trailers_still_consume_the_field_count_budget) {
    for (const bool over : {false, true}) {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        const auto discarded = ruvia::max_http_header_fields - 1 + static_cast<std::size_t>(over);
        std::vector<http3_wire_field> fields(discarded, {"content-length", "0"});
        fields.push_back({"x-checksum", "ok"});
        const auto wire = wire_headers({{":status", "200"}}) + wire_headers(fields);
        ASSERT_EQ(receive_http3_wire(peers.client_, 0, wire, true, peers.timestamp_, client).status_, ruvia::http3_transport_status::accepted);
        ASSERT_NE(client.header(0), nullptr);
        if (over) {
            EXPECT_TRUE(has_local_message_error(client, 0, true));
            EXPECT_FALSE(client.ended(0));
        } else {
            ASSERT_NE(client.end(0), nullptr);
            EXPECT_EQ(client.end(0)->field("x-checksum"), "ok");
            EXPECT_FALSE(client.end(0)->field("content-length"));
        }
    }
}

TEST(Ruvia, http3_prohibited_trailers_abort_only_the_affected_message) {
    http3_peers peers;
    http3_event_log server, client;
    ASSERT_TRUE(peers.send_request(0, {.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()}, false, server));
    ASSERT_EQ(receive_http3_wire(peers.server_, 0, wire_headers({{"te", "trailers"}}), true, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(has_local_message_error(server, 0, true));
    EXPECT_FALSE(server.ended(0));

    ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));
    const auto wire = wire_headers({{":status", "304"}, {"content-length", "8"}}) + wire_headers({{"etag", "\"v1\""}});
    ASSERT_EQ(receive_http3_wire_response(peers, 4, wire, true, client).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(has_local_message_error(client, 4, true));
    EXPECT_FALSE(client.ended(4));
    EXPECT_FALSE(peers.client_.connection_error() || peers.server_.connection_error());
}

TEST(Ruvia, http3_wire_trailers_filtering_separate_fin_rejection_and_budget) {
    // 1. Interim + final + forbidden trailers stripped.
    {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        const auto wire = wire_headers({{":status", "103"}, {"link", "</style.css>; rel=preload"}}) + wire_headers({{":status", "200"}, {"content-length", "3"}, {"x-head", "valid"}}) + wire_data("abc") + wire_headers({{"content-length", "999"}, {"host", "wrong.test"}, {"x-checksum", "sha-256=abc"}, {"server-timing", "db;dur=5"}});
        ASSERT_EQ(receive_http3_wire_response(peers, 0, wire, true, client).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(client.sequence_, "HHDE");
        EXPECT_EQ(client.headers_[0].status_->value(), 103);
        EXPECT_EQ(client.headers_[1].field("x-head"), "valid");
        const auto* end = client.end(0);
        ASSERT_NE(end, nullptr);
        EXPECT_EQ(end->trailers_.size(), 2U);
        EXPECT_FALSE(end->field("content-length") || end->field("host"));
        EXPECT_EQ(end->field("x-checksum"), "sha-256=abc");
    }
    // 2. Trailers retained per stream until separate FIN in reverse order.
    {
        http3_peers peers;
        constexpr std::array te{ruvia::http_header_view{"TE", "trailers"}};
        auto req = get_request_head;
        req.headers_ = te;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, req, true, server));
        ASSERT_TRUE(peers.send_request(4, req, true, server));
        ASSERT_EQ(receive_http3_wire_response(peers, 0, wire_headers({{":status", "200"}, {"content-length", "3"}, {"trailer", "etag"}}) + wire_data("abc") + wire_headers({{"etag", "\"abc\""}}), false, client).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(receive_http3_wire_response(peers, 4, wire_headers({{":status", "200"}, {"trailer", "etag"}}) + wire_headers({{"etag", "\"other\""}}), false, client).status_, ruvia::http3_transport_status::accepted);
        EXPECT_FALSE(peers.client_.header_block_in_progress());
        ASSERT_EQ(receive_http3_wire_response(peers, 4, {}, true, client).status_, ruvia::http3_transport_status::accepted);
        EXPECT_EQ(client.end(4)->field("etag"), "\"other\"");
        EXPECT_FALSE(client.ended(0));
        ASSERT_EQ(receive_http3_wire_response(peers, 0, {}, true, client).status_, ruvia::http3_transport_status::accepted);
        EXPECT_EQ(client.sequence_, "HDHEE");
        EXPECT_EQ(client.end(0)->field("etag"), "\"abc\"");
    }
    // 3. Invalid trailer sections rejected without publishing completion.
    const std::vector<std::vector<http3_wire_field>> bad_trailers{{{"x-checksum", "valid"}, {":status", "200"}}, {{"x-checksum", "valid"}, {":path", "/"}}, {{"x-checksum", "valid"}, {"te", "trailers"}}};
    for (const auto& t : bad_trailers) {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        ASSERT_EQ(receive_http3_wire_response(peers, 0, wire_headers({{":status", "200"}, {"content-length", "3"}}) + wire_data("abc"), false, client).status_, ruvia::http3_transport_status::accepted);
        const auto res = receive_http3_wire_response(peers, 0, wire_headers(t), true, client);
        EXPECT_FALSE(client.ended(0));
        EXPECT_TRUE(rejected_http3_message(res, peers.client_, client, 0, true));
    }
    // 4. Received request trailers obey shared byte budget.
    for (const bool over : {false, true}) {
        http3_peers peers({.settings_ = {.max_field_section_size_ = 2 * ruvia::max_http_header_bytes}});
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, {.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()}, false, server));
        constexpr std::string_view discarded = "host", n1 = "x-first", n2 = "x-final";
        constexpr auto budget = ruvia::max_http_header_bytes - discarded.size() - 1 - n1.size() - n2.size() - 3 * ruvia::http_field_line_overhead - 2;
        const std::string v1(budget / 2, 'a'), v2(budget - v1.size() + static_cast<std::size_t>(over), 'b');
        ASSERT_EQ(receive_http3_wire(peers.server_, 0, wire_headers({{discarded, "x"}, {n1, v1}, {n2, v2}}), true, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
        if (over) {
            EXPECT_EQ(server.end(0), nullptr);
            EXPECT_TRUE(has_local_message_error(server, 0, true));
        } else {
            ASSERT_NE(server.end(0), nullptr);
            EXPECT_EQ(server.end(0)->field(n1), v1);
            EXPECT_EQ(server.end(0)->field(n2), v2);
        }
        EXPECT_FALSE(peers.server_.connection_error());
    }
}

TEST(Ruvia, http3_response_submission_method_plan_and_expectation_signals) {
    // 1. Both HEAD paths end at headers; a successful CONNECT requires tunnel acceptance.
    {
        http3_peers peers;
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, head_request_head, true, server));
        ASSERT_TRUE(peers.send_request(4, head_request_head, true, server));
        ASSERT_EQ(peers.client_.submit_request_head(8, {.method_ = "CONNECT", .authority_ = "example.test:443"}), ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_server(server));

        ruvia::http_response h0;
        h0.header("content-length", "5");
        const auto s0 = peers.server_.submit_streaming_response_head(0, std::move(h0));
        ASSERT_TRUE(s0.has_value());
        EXPECT_EQ(s0->head_disposition(), ruvia::http_response_stream_head_disposition::message_ended);

        ruvia::http_response h4;
        h4.static_body(ruvia::static_text{"hello"});
        const auto s4 = peers.server_.submit_response_head(4, h4);
        ASSERT_TRUE(s4.has_value());
        EXPECT_FALSE(s4->send_body());
        EXPECT_EQ(s4->content_length(), 5U);

        ruvia::http_response h8;
        EXPECT_TRUE(rejected_with(peers.server_.submit_response_head(8, h8), ruvia::http_response_head_error::invalid_state));
        EXPECT_TRUE(rejected_with(peers.server_.submit_streaming_response_head(8, std::move(h8)), ruvia::http_response_head_error::invalid_state));
        ASSERT_TRUE(peers.server_.submit_connect_response_head(8, ruvia::http_response{}).has_value());

        ASSERT_TRUE(peers.to_client(client));
        for (const auto id : {0U, 4U}) {
            const auto* head = client.header(id);
            ASSERT_NE(head, nullptr);
            EXPECT_EQ(head->field("content-length"), "5");
            EXPECT_TRUE(head->stream_ended_ && client.ended(id));
        }
        ASSERT_NE(client.header(8), nullptr);
        EXPECT_FALSE(client.header(8)->stream_ended_ || client.ended(8));
        EXPECT_TRUE(client.body_.empty());
    }
    // 2. 100-continue and final response carry request content signals.
    for (const bool continue_first : {true, false}) {
        http3_peers peers;
        http3_event_log req;
        ASSERT_EQ(peers.client_.submit_request_head(0, {.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming(3), .expectation_ = ruvia::http_client_request_expectation::continue_}), ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_server(req));
        ASSERT_TRUE(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints)).has_value());
        if (continue_first) {
            ASSERT_TRUE(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::continue_)).has_value());
            ASSERT_TRUE(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::continue_)).has_value());
        }
        ruvia::http_response no_content;
        no_content.status(ruvia::http_status::no_content);
        ASSERT_TRUE(submit_buffered_response(peers.server_, 0, no_content));
        std::vector<std::optional<ruvia::http_client_request_content_signal>> interims;
        std::optional<ruvia::http_client_request_content_signal> final_sig;
        bool final_ended = false;
        ASSERT_TRUE(peers.to_client([&](ruvia::http3_event& ev) {
            if (const auto* info = ev.informational_head()) {
                EXPECT_EQ(info->head().protocol_version(), ruvia::http_protocol_version::http3);
                interims.push_back(info->request_content_signal());
            } else if (auto* h = ev.response_head()) {
                final_sig = h->request_content_signal();
                final_ended = h->stream_ended();
                EXPECT_EQ(std::move(*h).take_head().status(), ruvia::http_status::no_content);
            }
        }));
        EXPECT_TRUE(final_ended);
        if (continue_first) {
            ASSERT_EQ(interims.size(), 3U);
            EXPECT_FALSE(interims[0]);
            EXPECT_EQ(interims[1], ruvia::http_client_request_content_signal::continue_);
            EXPECT_FALSE(interims[2] || final_sig);
        } else {
            ASSERT_EQ(interims.size(), 1U);
            EXPECT_FALSE(interims[0]);
            EXPECT_EQ(final_sig, ruvia::http_client_request_content_signal::exchange_complete);
        }
    }
}

TEST(RuviaHttpPublicApi, http3_fingerprint_collector_formats_settings_and_pseudo_order) {
    using phase = ruvia::http_field_observation_phase;
    ruvia::http3_fingerprint_collector collector;
    collector.observe_frame({.stream_id_ = 2, .type_ = ruvia::http3_frame_type::settings, .payload_length_ = 12});
    collector.observe_field({.stream_id_ = 0, .phase_ = phase::begin});
    for (const std::string_view pseudo : {":method", ":authority", ":scheme", ":path", ":protocol"}) {
        collector.observe_field({.stream_id_ = 0, .phase_ = phase::field, .name_ = pseudo, .value_ = "x"});
    }
    collector.observe_field({.stream_id_ = 0, .phase_ = phase::end});
    EXPECT_TRUE(collector.complete() && !collector.failed());
    EXPECT_EQ(collector.fingerprint(), "4:12|0|m,a,s,p,pr");

    ruvia::http3_fingerprint_collector overflow({.max_frames_ = 32, .max_bytes_ = (~std::size_t{0})});
    overflow.observe_frame({.stream_id_ = 2, .type_ = ruvia::http3_frame_type::settings, .payload_length_ = 16});
    ASSERT_FALSE(overflow.failed());
    overflow.observe_frame({.stream_id_ = 2, .type_ = ruvia::http3_frame_type::goaway, .payload_length_ = (~std::uint64_t{0})});
    EXPECT_TRUE(overflow.failed());

    collector.reset();
    collector.observe_field({.stream_id_ = 0, .phase_ = phase::begin});
    collector.observe_field({.stream_id_ = 4, .phase_ = phase::field, .name_ = ":authority"});
    collector.observe_field({.stream_id_ = 4, .phase_ = phase::end});
    collector.observe_field({.stream_id_ = 0, .section_ = ruvia::http_field_section::trailer, .phase_ = phase::end});
    collector.observe_field({.stream_id_ = 0, .phase_ = phase::field, .name_ = ":method"});
    collector.observe_field({.stream_id_ = 0, .phase_ = phase::end});
    EXPECT_EQ(std::move(collector).take_fingerprint(), "|0|m");
    EXPECT_TRUE(collector.complete() && collector.fingerprint().empty());

    collector.reset();
    collector.observe_field({.stream_id_ = 4, .phase_ = phase::field, .name_ = "host"});
    collector.observe_field({.stream_id_ = 4, .phase_ = phase::field, .name_ = ":method"});
    collector.observe_field({.stream_id_ = 4, .phase_ = phase::end});
    EXPECT_TRUE(collector.failed() && collector.fingerprint().empty());

    // A fully decoded section can be fingerprinted even when its HTTP
    // semantics fail. The conflicting Host is not a QPACK error.
    collector.reset();
    http3_peers peers({.observers_ = collector.observers()});
    const auto fields = std::to_array<http3_wire_field>({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"host", "other.test"}});
    EXPECT_TRUE(rejected(receive_request(peers, fields, true), peers.server_));
    EXPECT_EQ(collector.fingerprint(), "|0|m,s,a,p");
}

TEST(Ruvia, http3_request_target_policy_and_zero_max_field_section_size) {
    constexpr std::string_view utf8_path = "/\xE6\x96\x87\xE6\xA1\xA3/[v1]?k=\xE5\x80\xBC|2";
    {
        http3_peers strict;
        EXPECT_EQ(strict.client_.submit_request_head(0, {.authority_ = "example.test", .target_ = utf8_path}), ruvia::http_submit_status::invalid_message);
        const auto fields = std::to_array<http3_wire_field>({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", utf8_path}});
        EXPECT_TRUE(rejected(receive_request(strict, fields, true), strict.server_));
    }
    {
        http3_peers proxy({.settings_ = {.request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8}}, {.settings_ = {.request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8}});
        const auto head = proxy.deliver_request_head(0, {.authority_ = "example.test", .target_ = utf8_path});
        ASSERT_TRUE(head.has_value());
        EXPECT_EQ(head->path(), utf8_path);
        const auto req = head->build_request();
        EXPECT_EQ(req.path(), "/\xE6\x96\x87\xE6\xA1\xA3/[v1]");
        EXPECT_EQ(req.raw_query(), "k=\xE5\x80\xBC|2");
    }
    for (const std::string_view bad : {"relative", "/a b", "/a#frag", "/a\\b", "/%ZZ", "/%00", "/\x80"}) {
        http3_peers proxy({.settings_ = {.request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8}});
        const auto fields = std::to_array<http3_wire_field>({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", bad}});
        EXPECT_TRUE(rejected(receive_request(proxy, fields, true), proxy.server_)) << bad;
    }
    EXPECT_THROW((void)ruvia::http3_connection::server({.settings_ = {.request_target_policy_ = static_cast<ruvia::http_request_target_policy>(99)}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http3_connection::client({.settings_ = {.request_target_policy_ = static_cast<ruvia::http_request_target_policy>(99)}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http3_connection::server({.settings_ = {.max_field_section_size_ = 0}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http3_connection::client({.settings_ = {.max_field_section_size_ = 0}}), std::invalid_argument);
}

TEST(Ruvia, http3_large_uppercase_outbound_field_names_205_data_discard_and_stream_progress) {
    http3_peers peers({.enable_connect_protocol_ = true});
    ASSERT_TRUE(peers.exchange_settings());
    EXPECT_EQ(peers.server_.received_stream_progress(), 0U);

    std::vector<std::string> names;
    std::vector<ruvia::http_header_view> views;
    for (std::size_t i = 0; i < 24; ++i) {
        names.push_back("X-Mixed-Case-Long-Header-Name-" + std::to_string(i));
    }
    for (const auto& n : names) {
        views.emplace_back(n, "val");
    }
    ASSERT_EQ(peers.client_.submit_request_head(0, {.authority_ = "example.test", .target_ = "/reset-205", .headers_ = views}), ruvia::http_submit_status::accepted);
    for (auto& n : names) {
        std::ranges::fill(n, 'q');
    }
    http3_event_log server, client;
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_GT(peers.server_.received_stream_progress(), 0U);
    EXPECT_EQ(server.headers_[0].field("x-mixed-case-long-header-name-0"), "val");
    EXPECT_EQ(server.headers_[0].field("x-mixed-case-long-header-name-23"), "val");

    ASSERT_EQ(receive_http3_wire_response(peers, 0, wire_headers({{":status", "205"}, {"content-length", "0"}}) + wire_data(""), true, client).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(client.data(0).empty() && client.ended(0));
}

static_assert(![]<typename T = ruvia::http3_client_options> {
    return requires(T o) { o.received_data_credit_sink_; };
}());
static_assert(![]<typename T = ruvia::http3_server_options> {
    return requires(T o) { o.received_data_credit_sink_; };
}());
static_assert([]<typename T = ruvia::http3_codec_options> {
    return requires(T o) { o.received_data_credit_sink_ = static_cast<ruvia::http3_received_data_credit_sink>(nullptr); };
}());

TEST(Ruvia, http3_stop_sending_and_reset_callbacks_abort_partial_header_block_and_writes) {
    http3_peers peers;
    http3_event_log client_log;
    ASSERT_TRUE(peers.exchange_settings());
    ASSERT_EQ(peers.client_.submit_request_head(0, {.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming(16)}), ruvia::http_submit_status::accepted);
    const auto wire = wire_headers({{":status", "200"}, {"x-partial", "header-section"}});
    const auto split = wire.size() / 2;
    ASSERT_EQ(receive_http3_wire_response(peers, 0, std::string_view(wire).substr(0, split), false, client_log).status_, ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.client_.header_block_in_progress());
    ASSERT_EQ(peers.client_.shutdown_stream_read(0, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.client_.shutdown_stream_write(0, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
    drain_events(peers.client_, client_log);
    ASSERT_EQ(client_log.transport_actions_.size(), 2U);
    EXPECT_FALSE(peers.client_.header_block_in_progress());
    ASSERT_EQ(receive_http3_wire_response(peers, 0, std::string_view(wire).substr(split), true, client_log).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(client_log.headers_.empty());
    EXPECT_TRUE(client_log.unprocessed_.empty());
    EXPECT_EQ(peers.client_.submit_data(0, "after-reset").status_, ruvia::http_data_submit_status::closed);
}

TEST(Ruvia, http3_final_goaway_cancels_unanswered_upload_and_rejects_late_request) {
    http3_peers peers;
    http3_event_log server_log, client_log;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server_log));
    ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
    ASSERT_TRUE(peers.to_client(client_log));

    ASSERT_EQ(peers.client_.submit_request_head(4, {.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming(16)}), ruvia::http_submit_status::accepted);

    ASSERT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
    client_log.clear();
    ASSERT_TRUE(peers.to_client(client_log));
    EXPECT_TRUE(has_local_reset_pair(client_log, 4, ruvia::http3_error_code::request_cancelled));
    EXPECT_EQ(client_log.unprocessed_, (std::vector<ruvia::http_stream_id>{4}));

    client_log.clear();
    ASSERT_EQ(receive_http3_wire_response(peers, 4, wire_headers({{":status", "200"}}), true, client_log).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(client_log.headers_.empty());
    EXPECT_EQ(peers.client_.submit_data(4, "after-reset").status_, ruvia::http_data_submit_status::closed);

    server_log.clear();
    ASSERT_EQ(receive_http3_wire(peers.server_, 4, wire_headers({{":method", "POST"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/rejected"}}), false, peers.timestamp_, server_log).status_, ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(peers.server_.header_block_in_progress());
    EXPECT_TRUE(has_local_reset_pair(server_log, 4, ruvia::http3_error_code::request_rejected));
    // The decoder stream must release references even if the rejected
    // request has not yet delivered the field section that uses them.
    ruvia::http3_stream_output out;
    ASSERT_EQ(peers.server_.peek_output(64, out).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(out.stream_id_, 11U);
    ASSERT_EQ(out.byte_size(), 1U);
    EXPECT_EQ(ruvia::as_chars(out.buffers_.front()), "\x44");

    // A reset echo must not obscure the server's original GOAWAY rejection.
    server_log.clear();
    ASSERT_EQ(peers.server_.shutdown_stream_read(4, ruvia::http3_error_code::request_rejected), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.close_stream(4, ruvia::http3_error_code::request_rejected, std::nullopt), ruvia::http3_transport_status::accepted);
    drain_events(peers.server_, server_log);
    ASSERT_EQ(server_log.sequence_, "C");
    EXPECT_EQ(server_log.closes_.front().source(), ruvia::http_stream_close_source::local);
    EXPECT_EQ(server_log.closes_.front().error(), ruvia::http3_error_code::request_rejected);
}

TEST(Ruvia, http3_connection_exposes_native_memory_budget_and_unified_data_end_stream) {
    EXPECT_THROW((void)ruvia::http3_connection::server({}, {.memory_ = {.max_bytes_ = 0}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http3_connection::server({}, {.memory_ = {.max_bytes_ = 64}}), std::bad_alloc);

    const ruvia::http3_codec_options codec{.memory_ = {.max_bytes_ = 512 * 1024}};
    http3_peers peers(ruvia::http3_connection::server({}, codec), ruvia::http3_connection::client({.settings_ = {.max_stream_output_bytes_ = 4}}, codec), http3_peers::control_streams::unbound);
    EXPECT_GT(peers.server_.live_native_memory_bytes(), 0U);
    EXPECT_GT(peers.client_.live_native_memory_bytes(), 0U);
    peers.bind();

    constexpr std::array headers{ruvia::http_header_view{"Content-Type", "application/octet-stream"}};
    ASSERT_EQ(peers.client_.submit_request_head(0, {.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .headers_ = headers, .content_ = ruvia::http_request_content_plan::streaming(5)}), ruvia::http_submit_status::accepted);
    const auto partial = peers.client_.submit_data(0, "hello", ruvia::http_stream_end::end_stream);
    EXPECT_EQ(partial.status_, ruvia::http_data_submit_status::backpressured);
    EXPECT_EQ(partial.consumed_bytes_, 4U);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(0), "hell");
    EXPECT_FALSE(server.ended(0));
    ASSERT_EQ(peers.client_.submit_data(0, "o", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(0), "hello");
    EXPECT_TRUE(server.ended(0));

    ASSERT_EQ(peers.client_.submit_request_head(4, {.method_ = "POST", .authority_ = "example.test", .target_ = "/empty-end", .headers_ = headers, .content_ = ruvia::http_request_content_plan::streaming()}), ruvia::http_submit_status::accepted);
    const auto empty_end = peers.client_.submit_data(4, "", ruvia::http_stream_end::end_stream);
    EXPECT_EQ(empty_end.status_, ruvia::http_data_submit_status::complete);
    EXPECT_EQ(empty_end.consumed_bytes_, 0U);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.ended(4));
}

TEST(Ruvia, http3_inbound_rejects_invalid_request_and_response_fields_incrementally) {
    http3_observation obs;
    http3_peers peers({.observers_ = {.field_observer_ = &http3_observation::field, .context_ = &obs}});
    const std::string noise(512, 'z');
    const auto bad_req = std::to_array<http3_wire_field>({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"host", "mismatch.test"}, {"x-trailing", noise}});
    EXPECT_TRUE(rejected(receive_request(peers, bad_req, true, 0), peers.server_, 0));
    EXPECT_FALSE(peers.server_.header_block_in_progress() || peers.server_.connection_error());
    ASSERT_EQ(obs.fields_.size(), bad_req.size() + 2);
    EXPECT_EQ(obs.fields_.back().phase_, ruvia::http_field_observation_phase::end);
    EXPECT_EQ(obs.fields_.back().field_index_, bad_req.size());

    http3_peers limited({.settings_ = {.max_field_section_size_ = 600}});
    EXPECT_EQ(receive_request(limited, bad_req, true).result_.status_, ruvia::http3_transport_status::protocol_error);
    EXPECT_EQ(limited.server_.connection_error(), ruvia::http3_error_code::excessive_load);

    http3_event_log slog, clog;
    ASSERT_TRUE(peers.send_request(4, get_request_head, true, slog));
    EXPECT_EQ(receive_http3_wire_response(peers, 4, wire_headers({{":status", "200"}, {"te", "trailers"}, {"x-tail", noise}}), true, clog).status_, ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(peers.client_.header_block_in_progress() || peers.client_.connection_error() || clog.names_message(4));
    EXPECT_TRUE(has_local_message_error(clog, 4, true));
}

TEST(Ruvia, http3_field_section_budget_counts_filtered_fields_and_resets_between_sections) {
    const auto fields = std::to_array<http3_wire_field>({{":method", "CONNECT"}, {":authority", "example.test:443"}, {"content-length", "0"}});
    std::uint64_t cost = 0;
    for (const auto& field : fields) {
        cost += 32 + field.name_.size() + field.value_.size();
    }
    http3_peers exact({.settings_ = {.max_field_section_size_ = cost}});
    ASSERT_TRUE(receive_request(exact, fields, false).head_);
    http3_peers limited({.settings_ = {.max_field_section_size_ = cost - 1}});
    const auto wire = wire_headers(fields);
    http3_event_log log;
    const std::string_view bytes(wire);
    ASSERT_EQ(receive_http3_wire(limited.server_, 0, bytes.substr(0, bytes.size() - 1), false, limited.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
    const auto result = receive_http3_wire(limited.server_, 0, bytes.substr(bytes.size() - 1), false, limited.timestamp_, log);
    EXPECT_EQ(result.status_, ruvia::http3_transport_status::protocol_error);
    EXPECT_EQ(result.error_code_, ruvia::http3_error_code::excessive_load);
    EXPECT_FALSE(log.names_message(0) || limited.server_.header_block_in_progress());

    http3_peers peers({}, {.settings_ = {.max_field_section_size_ = 256}});
    ASSERT_EQ(peers.client_.submit_request_head(0, get_request_head), ruvia::http_submit_status::accepted);
    const std::string value(150, 'x');
    const auto response = wire_headers({{":status", "103"}, {"x-hint", value}}) + wire_headers({{":status", "200"}, {"x-final", value}}) + wire_headers({{"x-tail", value}});
    ASSERT_EQ(receive_http3_wire_response(peers, 0, response, true, log).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(log.headers_.size(), 2U);
    EXPECT_EQ(log.headers_[0].field("x-hint"), value);
    EXPECT_EQ(log.headers_[1].field("x-final"), value);
    ASSERT_NE(log.end(0), nullptr);
    EXPECT_EQ(log.end(0)->field("x-tail"), value);
}

TEST(Ruvia, http3_malformed_response_with_fin_and_qpack_stream_cancellation) {
    const auto bad_wire = wire_headers({{":status", "200"}, {"te", "trailers"}});
    // 1. Malformed response with FIN publishes local stream_closed on close_stream.
    {
        http3_peers peers;
        http3_event_log slog, clog, open_log;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, slog));
        ASSERT_TRUE(peers.send_request(4, get_request_head, true, slog));
        EXPECT_EQ(receive_http3_wire_response(peers, 0, bad_wire, true, clog).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(clog.transport_actions_.size(), 1U);
        EXPECT_TRUE(has_local_message_error(clog, 0, true) && clog.closes_.empty());
        ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
        drain_events(peers.client_, clog);
        ASSERT_EQ(clog.closes_.size(), 1U);
        EXPECT_EQ(clog.closes_[0].error(), ruvia::http3_error_code::message_error);
        EXPECT_EQ(clog.closes_[0].source(), ruvia::http_stream_close_source::local);

        EXPECT_EQ(receive_http3_wire_response(peers, 4, bad_wire, false, open_log).status_, ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(has_local_message_error(open_log, 4, false) && !peers.client_.connection_error());
    }
    // 2. A stalled decoder stream must retain each Stream Cancellation
    // (RFC 9204 §4.4.2), including IDs that need a continuation byte.
    {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        http3_event_log server, client;
        constexpr std::array ids{0U, 4U, 64U};
        for (const auto id : ids) {
            ASSERT_TRUE(peers.send_request(id, get_request_head, true, server));
        }
        constexpr ruvia::http_stream_id decoder = 10;
        ASSERT_EQ(peers.client_.block_stream(decoder), ruvia::http3_transport_status::accepted);
        std::string expected;
        for (const auto id : ids) {
            ASSERT_EQ(receive_http3_wire_response(peers, id, bad_wire, false, client).status_, ruvia::http3_transport_status::accepted);
            EXPECT_TRUE(has_local_message_error(client, id, false));
            append_qpack_integer(expected, id, 6, 0x40);
        }
        ruvia::http3_stream_output out;
        EXPECT_EQ(peers.client_.peek_output(1, out).status_, ruvia::http3_transport_status::would_block);
        ASSERT_EQ(peers.client_.unblock_stream(decoder), ruvia::http3_transport_status::accepted);
        for (const char byte : expected) {
            ASSERT_EQ(peers.client_.peek_output(1, out).status_, ruvia::http3_transport_status::accepted);
            ASSERT_EQ(out.stream_id_, decoder);
            ASSERT_EQ(out.byte_size(), 1U);
            EXPECT_EQ(ruvia::as_chars(out.buffers_[0]).front(), byte);
            ASSERT_EQ(peers.client_.commit_output(decoder, 1), ruvia::http3_transport_status::accepted);
            ASSERT_EQ(peers.client_.acknowledge_output(decoder, 1), ruvia::http3_transport_status::accepted);
        }
        EXPECT_EQ(peers.client_.peek_output(1, out).status_, ruvia::http3_transport_status::would_block);
        ASSERT_TRUE(peers.send_request(68, get_request_head, true, server));
        ASSERT_TRUE(submit_no_content_response(peers.server_, 68));
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_TRUE(client.ended(68));
    }
}

TEST(Ruvia, http3_rejects_malformed_headers_nghttp3_would_silently_strip) {
    for (const bool with_observer : {false, true}) {
        for (const auto& bad : std::array<http3_wire_field, 4>{{{"", "empty-name"}, {"bad name", "value"}, {"x-ctrl", "line1\r\nline2"}, {"host", "evil.test@victim.test"}}}) {
            bool observed = false;
            ruvia::http3_server_options opts;
            if (with_observer) {
                opts.observers_.field_observer_ = +[](void* ctx, const ruvia::http3_field_metadata& f) noexcept {
                    if (f.phase_ == ruvia::http_field_observation_phase::field && (f.name_.empty() || f.name_ == "bad name" || f.name_ == "x-ctrl" || f.name_ == "host")) {
                        *static_cast<bool*>(ctx) = true;
                    }
                };
                opts.observers_.context_ = &observed;
            }
            http3_peers peers(opts);
            const auto fields = std::to_array<http3_wire_field>({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, bad});
            EXPECT_TRUE(rejected(receive_request(peers, fields, true), peers.server_)) << bad.name_;
            EXPECT_EQ(observed, with_observer);
        }
    }
}

TEST(Ruvia, http3_blocked_qpack_streams_unblock_incrementally_and_malformed_encoder_fails) {
    // 1. Blocked streams unblock incrementally as QPACK encoder inserts arrive; malformed stream 4 still fails closed.
    {
        http3_peers peers({.settings_ = {.max_field_section_size_ = 320, .qpack_max_dtable_capacity_ = 4096, .qpack_blocked_streams_ = 16}});
        http3_event_log slog;
        std::string control(1, '\x00');
        append_http3_wire_frame(control, 4, "");
        ASSERT_EQ(receive_http3_wire(peers.server_, 2, control, false, peers.timestamp_, slog).status_, ruvia::http3_transport_status::accepted);

        const auto blocked_hdr = [](std::size_t ric, std::initializer_list<http3_wire_field> lits) {
            std::string sec;
            append_qpack_integer(sec, ric + 1, 8, 0x00);
            append_qpack_integer(sec, 0, 7, 0x00);
            for (const auto& f : lits) {
                append_qpack_integer(sec, f.name_.size(), 3, 0x20);
                sec.append(f.name_);
                append_qpack_integer(sec, f.value_.size(), 7, 0x00);
                sec.append(f.value_);
            }
            sec.push_back(static_cast<char>(0x80));
            std::string wire;
            append_http3_wire_frame(wire, 1, sec);
            return wire;
        };
        const std::string trailer(100, 'z');
        const auto s0 = blocked_hdr(1, {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/one"}}) + wire_headers({{"x-tail", trailer}});
        const auto s4 = blocked_hdr(2, {{":method", "POST"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/two"}, {"host", "evil.test@victim.test"}}) + wire_data("payload");
        ASSERT_EQ(receive_http3_wire(peers.server_, 0, s0, true, peers.timestamp_, slog).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(receive_http3_wire(peers.server_, 4, s4, true, peers.timestamp_, slog).status_, ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(slog.headers_.empty());

        std::string enc1(1, '\x02');
        append_qpack_integer(enc1, 4096, 5, 0x20);
        append_qpack_integer(enc1, 5, 5, 0x40);
        enc1.append("x-one");
        append_qpack_integer(enc1, 5, 7, 0x00);
        enc1.append("alpha");
        ASSERT_EQ(receive_http3_wire(peers.server_, 6, enc1, false, peers.timestamp_, slog).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(slog.headers_.size(), 1U);
        EXPECT_EQ(slog.headers_[0].field("x-one"), "alpha");
        ASSERT_NE(slog.end(0), nullptr);
        EXPECT_EQ(slog.end(0)->field("x-tail"), trailer);
        EXPECT_FALSE(slog.names_message(4));
        EXPECT_TRUE(slog.transport_actions_.empty());

        std::string enc2;
        append_qpack_integer(enc2, 5, 5, 0x40);
        enc2.append("x-two");
        append_qpack_integer(enc2, 4, 7, 0x00);
        enc2.append("beta");
        ASSERT_EQ(receive_http3_wire(peers.server_, 6, enc2, false, peers.timestamp_, slog).status_, ruvia::http3_transport_status::accepted);
        EXPECT_EQ(slog.headers_.size(), 1U);
        EXPECT_FALSE(slog.names_message(4));
        // The request FIN arrived before QPACK unblocked. Only the response
        // can still be reset; no STOP_SENDING is possible on the request.
        ASSERT_EQ(slog.transport_actions_.size(), 1U);
        EXPECT_TRUE(has_local_action(slog, 4, ruvia::http3_error_code::message_error, ruvia::http3_transport_action::reset_stream));
        EXPECT_FALSE(peers.server_.connection_error());
    }
    // 2. Malformed QPACK encoder stream fails connection with or without frame observer.
    for (const bool with_obs : {false, true}) {
        http3_observation obs;
        ruvia::http3_server_options opts{.settings_ = {.qpack_max_dtable_capacity_ = 64}};
        if (with_obs) {
            opts.observers_.frame_observer_ = &http3_observation::frame;
            opts.observers_.context_ = &obs;
        }
        auto server = ruvia::http3_connection::server(opts);
        ASSERT_EQ(server.bind_control_streams(3, 7, 11), ruvia::http3_transport_status::accepted);
        std::string bad_enc(1, '\x02');
        append_qpack_integer(bad_enc, 128, 5, 0x20);
        http3_event_log log;
        std::uint64_t ts = 1;
        const auto res = receive_http3_wire(server, 6, bad_enc, false, ts, log);
        EXPECT_EQ(res.status_, ruvia::http3_transport_status::protocol_error);
        EXPECT_EQ(res.error_code_, ruvia::http3_error_code::qpack_encoder_stream_error);
        EXPECT_EQ(server.connection_error(), ruvia::http3_error_code::qpack_encoder_stream_error);
    }
}

#endif  // defined(RUVIA_ENABLE_HTTP3)
