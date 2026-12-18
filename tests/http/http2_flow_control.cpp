#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "http2_fixture.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "support/http2_hpack_fixture.h"

namespace {

using ruvia::test::http2::append_frame;
using ruvia::test::http2::append_header_section;
using ruvia::test::http2::append_request_fields;
using ruvia::test::http2::client_preface;
using ruvia::test::http2::client_response_wire;
using ruvia::test::http2::connected_peers;
using ruvia::test::http2::request_block;
using ruvia::test::http2::server_request_wire;
using ruvia::test::http2::server_without_preface;
using ruvia::test::http2::setting_payload;
using ruvia::test::http2::settings_frame;
using ruvia::test::http2::submit_buffered_response;
using ruvia::test::http2::take_request_head;
using ruvia::test::http2::take_upload_data;
using ruvia::test::http2::u32_bytes;

}  // namespace

TEST(Ruvia, http2_public_server_release_before_message_end_keeps_terminal_event) {
    auto server = server_without_preface();
    auto wire = server_request_wire({});
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);

    auto request = server.next_event();
    EXPECT_TRUE(request && request->request_head() != nullptr);
    ruvia::http_response response;
    EXPECT_TRUE(submit_buffered_response(server, 1, response) == ruvia::http_submit_status::accepted);
    request.reset();

    auto end = server.next_event();
    EXPECT_TRUE(end && end->message_end() != nullptr);
    EXPECT_TRUE(end->message_end()->stream_id() == 1);
    EXPECT_TRUE(end->message_end()->trailers().empty());
}

TEST(Ruvia, http2_public_server_request_snapshot_exposes_http_decisions) {
    auto block = request_block("POST", "/upload");
    ruvia::test::hpack_encoder::encode_header(block, "content-length", "1");
    ruvia::test::hpack_encoder::encode_header(block, "expect", "100-continue");
    auto wire = client_preface();
    append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 1, block);

    auto server = server_without_preface();
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
    auto event = server.next_event();
    auto* request = event ? event->request_head() : nullptr;
    EXPECT_TRUE(request != nullptr);
    if (request == nullptr) {
        return;
    }
    EXPECT_TRUE(request->snapshot().content_ == ruvia::http_request_content_indication::will_follow);
    EXPECT_TRUE(request->snapshot().body_open_);
    EXPECT_TRUE(!request->snapshot().connect_pending_);
    const auto plan = request->expectation_plan(ruvia::http_unsupported_expectation_policy::reject);
    EXPECT_TRUE(plan == ruvia::http_server_expectation_plan::send_continue);

    // The second upload fills Content-Length in the same feed as HEADERS.
    // END_STREAM is still pending, but a 100 response is no longer needed.
    std::string batch;
    append_frame(batch, ruvia::http2_frame_type::headers, 0x4, 3, block);
    append_frame(batch, ruvia::http2_frame_type::data, 0, 3, "x");
    ASSERT_EQ(server.feed(batch), ruvia::http2_feed_status::accepted);
    const auto received = server.next_event();
    ASSERT_TRUE(received && received->request_head());
    const auto& filled = *received->request_head();
    EXPECT_TRUE(filled.snapshot().body_open_);
    EXPECT_EQ(filled.snapshot().content_, ruvia::http_request_content_indication::no_content);
    EXPECT_EQ(filled.expectation_plan(ruvia::http_unsupported_expectation_policy::reject), ruvia::http_server_expectation_plan::no_action);
    const auto chunk = server.next_event();
    ASSERT_TRUE(chunk && chunk->data());
    EXPECT_EQ(chunk->data()->text(), "x");
}

TEST(Ruvia, http2_public_semantically_invalid_expectations_preserve_upload_boundaries) {
    for (const std::string_view expectation : {"bad field", "100-continue;foo=bar", "custom=\"unterminated", "100-continue, bad field"}) {
        auto server = ruvia::http2_connection::server({});
        auto block = request_block("POST", "/upload");
        ruvia::test::hpack_encoder::encode_header(block, "content-length", "3");
        ruvia::test::hpack_encoder::encode_header(block, "expect", expectation);
        auto wire = client_preface();
        append_header_section(wire, 1, block, false, true);
        EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
        auto event = server.next_event();
        auto* request = event ? event->request_head() : nullptr;
        EXPECT_TRUE(request != nullptr);
        if (!request) {
            continue;
        }
        EXPECT_EQ(request->stream_id(), std::uint32_t{1});
        const auto built_req = request->build_request();
        EXPECT_TRUE(built_req.header("Expect") == expectation);
        EXPECT_TRUE(request->snapshot().body_open_);
        EXPECT_TRUE(request->snapshot().content_ == ruvia::http_request_content_indication::will_follow);
        const auto rejected = request->expectation_plan(ruvia::http_unsupported_expectation_policy::reject);
        EXPECT_TRUE(rejected == ruvia::http_server_expectation_plan::reject_unsupported);
        EXPECT_EQ(ruvia::make_http_unsupported_expectation_error().status(), ruvia::http_status::expectation_failed);
        const auto ignored = request->expectation_plan(ruvia::http_unsupported_expectation_policy::ignore);
        const bool known_continue = expectation == "100-continue, bad field";
        EXPECT_TRUE(ignored == (known_continue ? ruvia::http_server_expectation_plan::send_continue : ruvia::http_server_expectation_plan::no_action));
        EXPECT_TRUE(!server.next_event());

        wire.clear();
        append_frame(wire, ruvia::http2_frame_type::data, 0, 1, "a");
        append_frame(wire, ruvia::http2_frame_type::data, 0x1, 1, "bc");
        EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
        std::string body;
        unsigned ends = 0;
        while (auto content = server.next_event()) {
            if (auto* chunk = content->data()) {
                EXPECT_EQ(chunk->stream_id(), std::uint32_t{1});
                body.append(chunk->text());
                (void)std::move(*chunk).take_credit();
            } else {
                const auto* end = content->message_end();
                EXPECT_TRUE(end != nullptr);
                if (end) {
                    EXPECT_EQ(end->stream_id(), std::uint32_t{1});
                    EXPECT_TRUE(end->trailers().empty());
                    ++ends;
                }
            }
        }
        EXPECT_EQ(body, "abc");
        EXPECT_EQ(ends, 1u);
        ruvia::http_response reply;
        EXPECT_TRUE(submit_buffered_response(server, 1, reply) == ruvia::http_submit_status::accepted);

        block.clear();
        append_request_fields(block, "GET", "/next");
        wire.clear();
        append_header_section(wire, 3, block, true, true);
        EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
        auto next = server.next_event();
        EXPECT_TRUE(next && next->request_head());
        if (next && next->request_head()) {
            EXPECT_EQ(next->request_head()->stream_id(), std::uint32_t{3});
            EXPECT_EQ(next->request_head()->request_view().path_, "/next");
            EXPECT_TRUE(submit_buffered_response(server, 3, reply) == ruvia::http_submit_status::accepted);
        }
        auto end = server.next_event();
        EXPECT_TRUE(end && end->message_end());
        if (end && end->message_end()) {
            EXPECT_EQ(end->message_end()->stream_id(), std::uint32_t{3});
        }
        EXPECT_TRUE(!server.next_event());
        EXPECT_TRUE(!server.connection_error());
    }
}

// body_open_ describes the head as published: a HEADERS frame without
// END_STREAM promises content events even when the DATA that completes the
// request arrived in the same feed() and the core already consumed it.
TEST(Ruvia, http2_public_server_request_snapshot_body_open_survives_batched_content) {
    for (const bool end_stream_on_headers : {false, true}) {
        const auto block = request_block("POST", "/upload");
        auto wire = client_preface();
        append_frame(wire, ruvia::http2_frame_type::headers, static_cast<std::uint8_t>(end_stream_on_headers ? 0x5 : 0x4), 1, block);
        if (!end_stream_on_headers) {
            append_frame(wire, ruvia::http2_frame_type::data, 0x1, 1, "x");
        }

        auto server = server_without_preface();
        EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
        auto event = server.next_event();
        auto* request = event ? event->request_head() : nullptr;
        EXPECT_TRUE(request != nullptr);
        if (request == nullptr) {
            return;
        }
        EXPECT_TRUE(request->snapshot().body_open_ == !end_stream_on_headers);
        EXPECT_EQ(request->snapshot().initial_end_stream_, end_stream_on_headers);
        EXPECT_EQ(request->content(), ruvia::http_request_content_indication::no_content);
        EXPECT_TRUE(!request->snapshot().connect_pending_);
        if (!end_stream_on_headers) {
            const auto chunk = server.next_event();
            EXPECT_TRUE(chunk && chunk->data() != nullptr && chunk->data()->text() == "x");
        }
        const auto end = server.next_event();
        EXPECT_TRUE(end && end->message_end() != nullptr);
    }
}

TEST(Ruvia, http2_interleaved_uploads_keep_wire_order_and_gate_input_until_the_last_chunk) {
    auto client = ruvia::http2_connection::client();
    auto server = ruvia::http2_connection::server();
    const ruvia::http_request_head_view upload{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()};
    const auto first = client.submit_request_head(upload);
    ASSERT_TRUE(first);
    ASSERT_EQ(client.submit_data(*first, "a").consumed_bytes_, 1U);
    const auto second = client.submit_request_head(upload);
    ASSERT_TRUE(second);
    ASSERT_EQ(client.submit_data(*second, "b", ruvia::http_stream_end::end_stream).consumed_bytes_, 1U);
    ASSERT_EQ(client.submit_data(*first, "c").consumed_bytes_, 1U);
    const auto wire = ruvia::test::drain_output(client);
    ASSERT_EQ(server.feed(wire), ruvia::http2_feed_status::accepted);

    const auto head = server.next_event();
    ASSERT_TRUE(head && head->request_head());
    EXPECT_EQ(head->request_head()->stream_id(), *first);
    std::optional<ruvia::http_received_data_credit> first_credit;
    take_upload_data(server, *first, "a", ruvia::http_stream_end::keep_open, first_credit);
    const auto sibling = server.next_event();
    ASSERT_TRUE(sibling && sibling->request_head());
    EXPECT_EQ(sibling->request_head()->stream_id(), *second);
    std::optional<ruvia::http_received_data_credit> second_credit;
    take_upload_data(server, *second, "b", ruvia::http_stream_end::end_stream, second_credit);

    ASSERT_EQ(client.submit_data(*first, "d", ruvia::http_stream_end::end_stream).consumed_bytes_, 1U);
    const auto tail = ruvia::test::drain_output(client);
    EXPECT_EQ(server.feed(tail), ruvia::http2_feed_status::events_pending);
    take_upload_data(server, *first, "c", ruvia::http_stream_end::keep_open, first_credit);
    ASSERT_EQ(server.feed(tail), ruvia::http2_feed_status::accepted);
    take_upload_data(server, *first, "d", ruvia::http_stream_end::end_stream, first_credit);
    EXPECT_FALSE(server.next_event());
}

TEST(Ruvia, http2_large_data_frame_preserves_payload_and_full_stream_id) {
    constexpr std::uint32_t frame_size = 65536;
    constexpr ruvia::http_stream_id id = 0x7fffffffU;
    auto server = ruvia::http2_connection::server({.initial_window_size_ = frame_size, .max_frame_size_ = frame_size});
    (void)ruvia::test::drain_output(server);

    auto wire = client_preface();
    append_frame(wire, ruvia::http2_frame_type::settings, 0x1, 0, {});
    const auto block = request_block("POST", "/");
    append_frame(wire, ruvia::http2_frame_type::headers, 0x4, id, block);
    const std::string payload(frame_size, 'x');
    append_frame(wire, ruvia::http2_frame_type::data, 0x1, id, payload);
    ASSERT_EQ(server.feed(wire), ruvia::http2_feed_status::accepted);
    const auto head = server.next_event();
    ASSERT_TRUE(head && head->request_head());
    std::optional<ruvia::http_received_data_credit> credit;
    take_upload_data(server, id, payload, ruvia::http_stream_end::end_stream, credit);
}

TEST(Ruvia, http2_consecutive_empty_ends_preserve_order_around_trailers_and_gate_the_next_feed) {
    auto client = ruvia::http2_connection::client();
    auto server = ruvia::http2_connection::server();
    const ruvia::http_request_head_view upload{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()};
    std::array<ruvia::http_stream_id, 4> ids{};
    for (auto& id : ids) {
        const auto stream = client.submit_request_head(upload);
        ASSERT_TRUE(stream);
        id = *stream;
    }
    const auto heads = ruvia::test::drain_output(client);
    ASSERT_EQ(server.feed(heads), ruvia::http2_feed_status::accepted);
    for (const auto id : ids) {
        const auto head = server.next_event();
        ASSERT_TRUE(head && head->request_head());
        ASSERT_EQ(head->request_head()->stream_id(), id);
    }

    ASSERT_EQ(client.finish_stream(ids[2]), ruvia::http_finish_status::accepted);
    ASSERT_EQ(client.finish_stream(ids[0]), ruvia::http_finish_status::accepted);
    ASSERT_EQ(client.finish_request(ids[1], {{"x-end", "kept"}}), ruvia::http_finish_status::accepted);
    ASSERT_EQ(client.finish_stream(ids[3]), ruvia::http_finish_status::accepted);
    const auto ends = ruvia::test::drain_output(client);
    ASSERT_EQ(server.feed(ends), ruvia::http2_feed_status::accepted);
    ASSERT_TRUE(client.submit_request_head(upload));
    const auto next = ruvia::test::drain_output(client);
    for (const auto id : {ids[2], ids[0], ids[1], ids[3]}) {
        EXPECT_EQ(server.feed(next), ruvia::http2_feed_status::events_pending);
        const auto event = server.next_event();
        ASSERT_TRUE(event && event->message_end());
        const auto& end = *event->message_end();
        EXPECT_EQ(end.stream_id(), id);
        if (id == ids[1]) {
            ASSERT_EQ(end.trailers().size(), 1U);
            EXPECT_EQ(end.trailers().front().value(), "kept");
        } else {
            EXPECT_TRUE(end.trailers().empty());
        }
    }
    ASSERT_EQ(server.feed(next), ruvia::http2_feed_status::accepted);
    const auto head = server.next_event();
    EXPECT_TRUE(head && head->request_head());
}

TEST(Ruvia, http2_public_client_reset_before_terminal_events_drain_keeps_events_readable) {
    auto client = ruvia::http2_connection::client({});
    const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/", .content_ = ruvia::http_request_content_plan::streaming()});
    EXPECT_TRUE(submitted.has_value());
    auto wire = client_response_wire({}, false, true);
    EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
    const auto reset = client.submit_reset(1, ruvia::http2_error_code::cancel);
    EXPECT_TRUE(reset == ruvia::http_submit_status::accepted);

    bool saw_head = false;
    bool saw_end = false;
    while (const auto event = client.next_event()) {
        if (event->response_head() != nullptr) {
            saw_head = true;
            EXPECT_TRUE(event->response_head()->head().status() == ruvia::http_status::ok);
        }
        if (event->message_end() != nullptr) {
            saw_end = true;
            EXPECT_TRUE(event->message_end()->trailers().empty());
        }
    }
    EXPECT_TRUE(saw_head);
    EXPECT_TRUE(saw_end);
}

TEST(Ruvia, http2_public_streaming_known_length_keeps_upload_open_for_trailers) {
    for (const std::uint64_t length : {0U, 3U}) {
        auto client = ruvia::http2_connection::client({});
        auto server = ruvia::http2_connection::server({});
        ruvia::test::output_relay relay;
        auto exchange_value = [&](auto& from, auto& to) {
            EXPECT_TRUE(relay.feed(from, to) == ruvia::http2_feed_status::accepted);
        };
        exchange_value(client, server);
        exchange_value(server, client);
        const auto head = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming(length)});
        EXPECT_TRUE(head.has_value());
        exchange_value(client, server);
        bool saw_end = false;
        std::optional<ruvia::http_stream_request_head_event> received_head;
        while (auto event = server.next_event()) {
            if (auto* request = event->request_head()) {
                const auto built_req = request->build_request();
                EXPECT_EQ(built_req.header("content-length").value_or(""), length == 0 ? "0" : "3");
                received_head.emplace(std::move(*request));
            }
            saw_end |= event->message_end() != nullptr;
        }
        EXPECT_TRUE(!saw_end);
        const std::array<ruvia::http_header_view, 1> trailers{{{"x-end", "retained"}}};
        if (length != 0) {
            // Content short of the declared length is a value; nothing changes.
            EXPECT_TRUE(client.finish_request(1, trailers) == ruvia::http_finish_status::invalid_message);
            EXPECT_TRUE(client.submit_data(1, "abc", ruvia::http_stream_end::keep_open, 65535).status_ == ruvia::http_data_submit_status::complete);
        }
        // So is a trailer field that may not appear in request trailers.
        const std::array<ruvia::http_header_view, 1> forbidden{{{"content-length", "3"}}};
        EXPECT_TRUE(client.finish_request(1, forbidden) == ruvia::http_finish_status::invalid_message);
        EXPECT_TRUE(client.finish_request(1, trailers) == ruvia::http_finish_status::accepted);
        exchange_value(client, server);
        while (auto event = server.next_event()) {
            if (const auto* end = event->message_end()) {
                saw_end = true;
                EXPECT_EQ(end->trailers().size(), std::size_t{1});
                if (!end->trailers().empty()) {
                    EXPECT_EQ(end->trailers()[0].value(), "retained");
                }
            }
        }
        EXPECT_TRUE(saw_end);
    }
}

TEST(Ruvia, http2_public_push_request_lease_preserves_fields_and_releases_repeated_streams) {
    {
        auto client = ruvia::http2_connection::client({.enable_push_ = true});
        auto server = ruvia::http2_connection::server({});
        ruvia::test::output_relay relay;
        auto exchange_value = [&](auto& from, auto& to) {
            EXPECT_TRUE(relay.feed(from, to) == ruvia::http2_feed_status::accepted);
        };
        exchange_value(client, server);
        exchange_value(server, client);
        const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/"});
        EXPECT_TRUE(submitted.has_value());
        exchange_value(client, server);
        auto parent = take_request_head(server);
        EXPECT_TRUE(parent.has_value());
        const std::array<ruvia::http_header_view, 3> headers{{{"host", "EXAMPLE.test:443"}, {"cookie", "a=1"}, {"x-push", "request"}}};
        for (unsigned repeat = 0; repeat != 100; ++repeat) {
            auto pushed = server.submit_push_request(*submitted, {.authority_ = "example.test", .target_ = "/asset?version=1", .headers_ = headers});
            EXPECT_TRUE(pushed.has_value());
            if (!pushed) {
                break;
            }
            const auto request = pushed->build_request();
            EXPECT_TRUE(request.scheme() == "https" && request.authority() == "example.test");
            EXPECT_TRUE(request.path() == "/asset" && request.query_string() == "version=1");
            EXPECT_TRUE(request.header("cookie") == "a=1");
            EXPECT_TRUE(request.header("host") == "EXAMPLE.test:443");
            EXPECT_TRUE(request.header("x-push") == "request");
            ruvia::http_response response;
            EXPECT_TRUE(submit_buffered_response(server, pushed->stream_id(), response) == ruvia::http_submit_status::accepted);
            exchange_value(server, client);
            unsigned promised = 0;
            unsigned ended = 0;
            while (auto event = client.next_event()) {
                if (const auto* promise = event->push_promise()) {
                    ++promised;
                    EXPECT_TRUE(promise->request_.target_ == "/asset?version=1");
                }
                if (event->message_end()) {
                    ++ended;
                }
            }
            EXPECT_TRUE(promised == 1 && ended == 1);
            exchange_value(client, server);
            while (server.next_event()) {
            }
        }
    }
}

TEST(Ruvia, http2_public_request_reset_keeps_events_consumable) {
    for (const bool split_input : {false, true}) {
        auto server = server_without_preface();
        auto wire = server_request_wire({});
        if (split_input) {
            const auto prefix_size = wire.size() - 1;
            EXPECT_TRUE(server.feed(std::string_view(wire).substr(0, prefix_size)) == ruvia::http2_feed_status::accepted);
            wire.erase(0, prefix_size);
        }
        const char cancel[] = {0, 0, 0, 8};
        append_frame(wire, ruvia::http2_frame_type::rst_stream, 0, 1, std::string_view(cancel, sizeof(cancel)));
        EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
        EXPECT_TRUE(!server.connection_error().has_value());
        bool saw_close = false;
        std::size_t request_heads = 0;
        while (auto event = server.next_event()) {
            saw_close = saw_close || event->stream_closed() != nullptr;
            if (auto* request = event->request_head()) {
                ++request_heads;
                EXPECT_EQ(request->request_view().path_, std::string_view("/upload"));
            }
        }
        EXPECT_TRUE(saw_close);
        EXPECT_EQ(request_heads, std::size_t{1});
    }
}

TEST(Ruvia, http2_public_closed_request_lease_does_not_overflow_settings) {
    auto server = server_without_preface();
    const auto request_wire = server_request_wire({});
    EXPECT_TRUE(server.feed(request_wire) == ruvia::http2_feed_status::accepted);
    auto request = server.next_event();
    auto* request_head = request ? request->request_head() : nullptr;
    EXPECT_TRUE(request_head != nullptr);
    while (server.next_event()) {
    }
    std::string wire;
    const char increment[] = {0x7f, static_cast<char>(0xff), 0, 0};
    append_frame(wire, ruvia::http2_frame_type::window_update, 0, 1, std::string_view(increment, sizeof(increment)));
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
    ruvia::http_response response;
    EXPECT_TRUE(submit_buffered_response(server, 1, response) == ruvia::http_submit_status::accepted);
    while (server.next_event()) {
    }
    (void)ruvia::test::drain_output(server);
    wire.clear();
    append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, setting_payload(ruvia::http2_setting_id::initial_window_size, 65536));
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
    EXPECT_TRUE(!server.connection_error().has_value());
}

TEST(Ruvia, http2_public_server_refuses_stream_beyond_advertised_concurrency) {
    auto server = server_without_preface();
    const auto block = request_block("GET", "/");

    // The server advertises SETTINGS_MAX_CONCURRENT_STREAMS = 128. One HEADERS
    // beyond that limit is a stream error (RFC 9113 5.1.2), not a connection error.
    constexpr std::uint32_t advertised_limit = 128;
    auto wire = client_preface();
    for (std::uint32_t index = 0; index <= advertised_limit; ++index) {
        append_frame(wire, ruvia::http2_frame_type::headers, 0x5, index * 2 + 1, block);
    }
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
    EXPECT_TRUE(!server.connection_error().has_value());

    std::string refused;
    append_frame(refused, ruvia::http2_frame_type::rst_stream, 0, advertised_limit * 2 + 1, u32_bytes(static_cast<std::uint32_t>(ruvia::http2_error_code::refused_stream)));
    EXPECT_TRUE(ruvia::test::drain_output(server).ends_with(std::string_view(refused)));

    std::size_t request_heads = 0;
    while (auto event = server.next_event()) {
        if (event->request_head() != nullptr) {
            ++request_heads;
        }
    }
    EXPECT_EQ(request_heads, std::size_t{advertised_limit});
}

TEST(Ruvia, http2_public_reports_available_client_request_streams_without_reserving) {
    auto server = ruvia::http2_connection::server({});
    EXPECT_EQ(server.available_request_streams(4), std::size_t{0});

    auto client = ruvia::http2_connection::client({});
    EXPECT_EQ(client.available_request_streams(1000), std::size_t{128});
    EXPECT_EQ(client.available_request_streams(0), std::size_t{0});
    const auto settings = settings_frame(setting_payload(ruvia::http2_setting_id::max_concurrent_streams, 2));
    EXPECT_TRUE(client.feed(settings) == ruvia::http2_feed_status::accepted);
    while (client.next_event()) {
    }
    EXPECT_EQ(client.available_request_streams(4), std::size_t{2});
    EXPECT_EQ(client.available_request_streams(1), std::size_t{1});

    const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.authority_ = "example.test"});
    EXPECT_TRUE(submitted.has_value());
    EXPECT_EQ(client.available_request_streams(4), std::size_t{1});
    if (submitted) {
        EXPECT_TRUE(client.submit_reset(*submitted, ruvia::http2_error_code::cancel) == ruvia::http_submit_status::accepted);
    }
    EXPECT_EQ(client.available_request_streams(4), std::size_t{2});

    EXPECT_TRUE(client.begin_drain() == ruvia::http_submit_status::accepted);
    EXPECT_EQ(client.available_request_streams(4), std::size_t{0});
    (void)ruvia::test::drain_output(client);
    const auto draining = client.submit_request_head({.authority_ = "example.test"});
    EXPECT_EQ(draining, decltype(draining)(tl::unexpect, ruvia::http_submit_status::closed));
    EXPECT_FALSE(client.wants_write());
    EXPECT_TRUE(client.drained());
}

TEST(Ruvia, http2_public_request_capacity_accounts_for_closed_streams_with_held_credit) {
    ruvia::test::output_relay relay;
    auto [client, server] = connected_peers(relay, {.max_concurrent_streams_ = 1});

    const ruvia::http_request_head_view request{.authority_ = "example.test"};
    std::array<std::optional<ruvia::http_received_data_credit>, 4> credits;
    for (auto& credit : credits) {
        ASSERT_EQ(client.available_request_streams(1), 1U);
        const auto submitted = client.submit_request_head(request);
        ASSERT_TRUE(submitted.has_value());
        relay.transfer(client, server);
        const auto request_head = server.next_event();
        ASSERT_TRUE(request_head && request_head->request_head());
        const auto request_end = server.next_event();
        ASSERT_TRUE(request_end && request_end->message_end());

        ruvia::http_response response;
        response.body("x");
        ASSERT_EQ(submit_buffered_response(server, *submitted, response), ruvia::http_submit_status::accepted);
        relay.transfer(server, client);
        const auto response_head = client.next_event();
        ASSERT_TRUE(response_head && response_head->response_head());
        auto body = client.next_event();
        ASSERT_TRUE(body && body->data());
        credit.emplace(std::move(*body->data()).take_credit());
        const auto end = client.next_event();
        ASSERT_TRUE(end && end->message_end());
        EXPECT_EQ(end->message_end()->stream_id(), *submitted);
    }

    EXPECT_EQ(client.available_request_streams(1), 0U);
    const auto blocked = client.submit_request_head(request);
    ASSERT_FALSE(blocked.has_value());
    EXPECT_EQ(blocked.error(), ruvia::http_submit_status::local_stream_capacity_reached);

    credits.front().reset();
    EXPECT_EQ(client.available_request_streams(1), 1U);
    const auto resumed = client.submit_request_head(request);
    ASSERT_TRUE(resumed.has_value());
    EXPECT_EQ(client.submit_reset(*resumed, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
    ASSERT_EQ(client.begin_drain(), ruvia::http_submit_status::accepted);
    EXPECT_FALSE(client.drained());
    for (auto& credit : credits) {
        credit.reset();
    }
    EXPECT_TRUE(client.drained());
}

TEST(Ruvia, http2_public_lowered_peer_stream_limit_preserves_open_and_half_closed_requests) {
    ruvia::test::output_relay relay;
    auto [client, server] = connected_peers(relay, {}, {.max_concurrent_streams_ = 2});

    using submission = tl::expected<ruvia::http_stream_id, ruvia::http_submit_status>;
    constexpr ruvia::http_stream_id first_id = 1;
    constexpr ruvia::http_stream_id upload_id = 3;
    constexpr ruvia::http_stream_id next_id = 5;
    const ruvia::http_request_head_view request{.authority_ = "example.test"};
    ASSERT_EQ(client.submit_request_head(request), submission{first_id});
    ASSERT_EQ(client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming()}), submission{upload_id});
    relay.transfer(client, server);
    const auto first = server.next_event();
    ASSERT_TRUE(first && first->request_head());
    EXPECT_EQ(first->request_head()->stream_id(), first_id);
    const auto first_end = server.next_event();
    ASSERT_TRUE(first_end && first_end->message_end());
    const auto upload = server.next_event();
    ASSERT_TRUE(upload && upload->request_head());
    EXPECT_EQ(upload->request_head()->stream_id(), upload_id);
    EXPECT_TRUE(upload->request_head()->snapshot().body_open_);

    // The server lets both existing streams finish under the lower limit.
    ASSERT_EQ(server.submit_max_concurrent_streams(1), ruvia::http_submit_status::accepted);
    relay.transfer(server, client);
    relay.transfer(client, server);
    ASSERT_TRUE(client.peer_settings());
    EXPECT_EQ(client.peer_settings()->max_concurrent_streams_, 1U);
    EXPECT_EQ(client.available_request_streams(2), 0U);
    EXPECT_EQ(client.submit_request_head(request), submission(tl::unexpect, ruvia::http_submit_status::peer_stream_limit_reached));
    EXPECT_FALSE(client.wants_write());
    EXPECT_FALSE(client.draining());
    EXPECT_FALSE(client.next_event());

    for (const auto id : {first_id, upload_id}) {
        ASSERT_EQ(submit_buffered_response(server, id, ruvia::http_response{}), ruvia::http_submit_status::accepted);
        relay.transfer(server, client);
        const auto head = client.next_event();
        ASSERT_TRUE(head && head->response_head());
        EXPECT_EQ(head->response_head()->stream_id(), id);
        const auto end = client.next_event();
        ASSERT_TRUE(end && end->message_end());
        EXPECT_EQ(end->message_end()->stream_id(), id);
        // The upload occupies the one slot even after its response has ended.
        EXPECT_EQ(client.available_request_streams(2), 0U);
        EXPECT_EQ(client.submit_request_head(request), submission(tl::unexpect, ruvia::http_submit_status::peer_stream_limit_reached));
        EXPECT_FALSE(client.wants_write());
    }

    ASSERT_EQ(server.submit_max_concurrent_streams(2), ruvia::http_submit_status::accepted);
    relay.transfer(server, client);
    EXPECT_EQ(client.available_request_streams(2), 1U);
    ASSERT_EQ(client.submit_request_head(request), submission{next_id});
    EXPECT_EQ(client.available_request_streams(2), 0U);
    relay.transfer(client, server);
    const auto next = server.next_event();
    ASSERT_TRUE(next && next->request_head());
    EXPECT_EQ(next->request_head()->stream_id(), next_id);
    const auto next_end = server.next_event();
    ASSERT_TRUE(next_end && next_end->message_end());

    const auto sent = client.submit_data(upload_id, "x", ruvia::http_stream_end::end_stream, 1);
    ASSERT_EQ(sent.status_, ruvia::http_data_submit_status::complete);
    EXPECT_EQ(sent.consumed_bytes_, 1U);
    relay.transfer(client, server);
    const auto body = server.next_event();
    ASSERT_TRUE(body && body->data());
    EXPECT_EQ(body->data()->stream_id(), upload_id);
    EXPECT_EQ(body->data()->text(), "x");
    const auto upload_end = server.next_event();
    ASSERT_TRUE(upload_end && upload_end->message_end());
    EXPECT_EQ(upload_end->message_end()->stream_id(), upload_id);
    EXPECT_EQ(client.available_request_streams(2), 1U);
    EXPECT_FALSE(client.connection_error());
    EXPECT_FALSE(server.connection_error());
}

TEST(Ruvia, http2_public_peer_goaway_does_not_reopen_requests_when_zero_limit_is_raised) {
    ruvia::test::output_relay relay;
    auto [client, server] = connected_peers(relay, {}, {.max_concurrent_streams_ = 2});

    using submission = tl::expected<ruvia::http_stream_id, ruvia::http_submit_status>;
    constexpr ruvia::http_stream_id first_id = 1;
    constexpr ruvia::http_stream_id in_flight_id = 3;
    const ruvia::http_request_head_view request{.authority_ = "example.test"};
    ASSERT_EQ(client.submit_request_head(request), submission{first_id});
    relay.transfer(client, server);
    const auto first = server.next_event();
    ASSERT_TRUE(first && first->request_head());
    EXPECT_EQ(first->request_head()->stream_id(), first_id);
    const auto first_end = server.next_event();
    ASSERT_TRUE(first_end && first_end->message_end());
    ASSERT_EQ(client.submit_request_head(request), submission{in_flight_id});
    const auto in_flight = ruvia::test::drain_output(client);
    ASSERT_FALSE(in_flight.empty());

    ASSERT_EQ(server.submit_max_concurrent_streams(0), ruvia::http_submit_status::accepted);
    relay.transfer(server, client);
    ASSERT_TRUE(client.peer_settings());
    EXPECT_EQ(client.peer_settings()->max_concurrent_streams_, 0U);
    EXPECT_EQ(client.submit_request_head(request), submission(tl::unexpect, ruvia::http_submit_status::peer_stream_limit_reached));
    EXPECT_FALSE(client.draining());
    EXPECT_FALSE(client.next_event());

    ASSERT_EQ(server.finish_drain(), ruvia::http_submit_status::accepted);
    relay.transfer(server, client);
    ASSERT_TRUE(client.peer_draining());
    const auto goaway = client.next_event();
    ASSERT_TRUE(goaway && goaway->goaway());
    EXPECT_EQ(goaway->goaway()->last_stream_id(), first_id);
    EXPECT_EQ(goaway->goaway()->error(), ruvia::http2_error_code::no_error);
    const auto retry = client.next_event();
    ASSERT_TRUE(retry && retry->request_unprocessed());
    EXPECT_EQ(retry->request_unprocessed()->stream_id(), in_flight_id);
    EXPECT_FALSE(client.next_event());
    EXPECT_EQ(client.submit_request_head(request), submission(tl::unexpect, ruvia::http_submit_status::closed));

    ASSERT_EQ(server.submit_max_concurrent_streams(2), ruvia::http_submit_status::accepted);
    relay.transfer(server, client);
    EXPECT_EQ(client.peer_settings()->max_concurrent_streams_, 2U);
    EXPECT_EQ(client.available_request_streams(2), 0U);
    EXPECT_EQ(client.submit_request_head(request), submission(tl::unexpect, ruvia::http_submit_status::closed));

    ASSERT_EQ(server.feed(in_flight), ruvia::http2_feed_status::accepted);
    EXPECT_FALSE(server.next_event());
    relay.transfer(client, server);
    ASSERT_EQ(submit_buffered_response(server, first_id, ruvia::http_response{}), ruvia::http_submit_status::accepted);
    relay.transfer(server, client);
    const auto head = client.next_event();
    ASSERT_TRUE(head && head->response_head());
    EXPECT_EQ(head->response_head()->stream_id(), first_id);
    const auto end = client.next_event();
    ASSERT_TRUE(end && end->message_end());
    EXPECT_EQ(end->message_end()->stream_id(), first_id);
    EXPECT_TRUE(client.drained());
    EXPECT_FALSE(client.connection_error());
    EXPECT_FALSE(server.connection_error());
}

namespace {

bool http2_client_submits_field(std::string_view name, std::string_view value) {
    auto client = ruvia::http2_connection::client({});
    const std::array headers{ruvia::http_header_view{name, value}};
    const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/", .headers_ = headers, .content_ = ruvia::http_request_content_plan::streaming()});
    return submitted.has_value();
}

bool http2_server_accepts_field(std::string_view name, std::string_view value) {
    auto block = request_block("GET", "/");
    ruvia::test::hpack_encoder::encode_header(block, name, value);
    auto wire = client_preface();
    append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 1, block);

    auto server = server_without_preface();
    if (server.feed(wire) != ruvia::http2_feed_status::accepted) {
        return false;
    }
    while (auto event = server.next_event()) {
        if (event->request_head() != nullptr) {
            return true;
        }
    }
    return false;
}

auto submit_field_request(ruvia::http2_connection& client, unsigned entry, std::span<const ruvia::http_header_view> fields, ruvia::http_request_field_source source) {
    switch (entry) {
        case 0:
            return client.submit_request_head(ruvia::http_request_head_view{.authority_ = "example.test", .headers_ = fields, .field_source_ = source});
        case 1:
            return client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .headers_ = fields, .content_ = ruvia::http_request_content_plan::streaming(), .field_source_ = source});
        case 2:
            return client.submit_request_head(ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "example.test:443", .headers_ = fields, .field_source_ = source});
        default:
            return client.submit_request_head(ruvia::http_request_head_view{.method_ = "CONNECT", .protocol_ = "example", .authority_ = "example.test:443", .target_ = "/tunnel", .headers_ = fields, .field_source_ = source});
    }
}

}  // namespace

TEST(Ruvia, http2_public_client_generates_framing_and_expectation_fields_itself) {
    for (const auto& [name, value] : {std::pair<std::string_view, std::string_view>{"expect", "100-continue"}, {"Expect", "foo=bar"}, {"content-length", "0"}, {"Content-Length", "3"}}) {
        EXPECT_TRUE(!http2_client_submits_field(name, value));
    }
}

TEST(Ruvia, http2_public_te_allows_only_trailers_with_list_ows) {
    for (const std::string_view value : {"trailers", "TRAILERS", "trailers , trailers"}) {
        EXPECT_TRUE(http2_client_submits_field("te", value));
        EXPECT_TRUE(http2_server_accepts_field("te", value));
    }
    for (const std::string_view value : {"gzip", "trailers, gzip", "trailers;q=1"}) {
        EXPECT_TRUE(!http2_client_submits_field("te", value));
        EXPECT_TRUE(!http2_server_accepts_field("te", value));
    }
}

TEST(Ruvia, http2_public_received_te_accepts_empty_lists_without_dropping_fields) {
    for (const std::string_view value : {"", ",,", ", trailers,,"}) {
        auto block = request_block("GET", "/");
        ruvia::test::hpack_encoder::encode_header(block, "te", value);
        ruvia::test::hpack_encoder::encode_header(block, "x-after", "kept");
        auto wire = client_preface();
        append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 1, block);

        auto server = server_without_preface();
        EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
        auto event = server.next_event();
        auto* request = event ? event->request_head() : nullptr;
        EXPECT_TRUE(request != nullptr);
        if (request == nullptr) {
            continue;
        }
        const auto built_req = request->build_request();
        EXPECT_TRUE(built_req.header("te") == std::optional<std::string_view>{value});
        EXPECT_TRUE(built_req.header("x-after") == std::string_view("kept"));
        const auto end = server.next_event();
        EXPECT_TRUE(end && end->message_end() && end->message_end()->stream_id() == 1);
        EXPECT_TRUE(!server.connection_error());
        ruvia::http_response response;
        EXPECT_TRUE(submit_buffered_response(server, 1, response) == ruvia::http_submit_status::accepted);
    }
}

TEST(Ruvia, http2_public_normalized_request_capacity_accepts_many_fields_within_byte_budget) {
    for (const std::size_t fields : {std::size_t{63}, std::size_t{80}}) {
        for (const bool explicit_host : {false, true}) {
            for (const unsigned cookies : {0U, 1U, 2U}) {
                auto wire = client_preface();
                auto block = request_block("GET", "/capacity?x=kept");
                if (explicit_host) {
                    ruvia::test::hpack_encoder::encode_header(block, "host", "EXAMPLE.test:443");
                }
                for (unsigned i = 0; i < cookies; ++i) {
                    ruvia::test::hpack_encoder::encode_header(block, "cookie", i == 0 ? "a=1" : "b=2");
                }
                for (std::size_t i = static_cast<std::size_t>(explicit_host) + cookies; i < fields; ++i) {
                    ruvia::test::hpack_encoder::encode_header(block, "x-pad", "value");
                }
                append_header_section(wire, 1, block, true, true);
                block.clear();
                append_request_fields(block, "GET", "/next");
                append_header_section(wire, 3, block, true, false);
                auto server = ruvia::http2_connection::server({});
                EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
                const auto normalized = fields - cookies + static_cast<std::size_t>(cookies != 0) + static_cast<std::size_t>(!explicit_host);
                unsigned first_heads = 0;
                unsigned first_ends = 0;
                unsigned resets = 0;
                unsigned following_heads = 0;
                unsigned following_ends = 0;
                while (auto event = server.next_event()) {
                    if (auto* head = event->request_head()) {
                        const auto id = head->stream_id();
                        if (id == 1) {
                            ++first_heads;
                            const auto built_req = head->build_request();
                            EXPECT_EQ(built_req.headers().size(), normalized);
                            EXPECT_EQ(built_req.header("Host").value_or(""), explicit_host ? "EXAMPLE.test:443" : "example.test");
                            EXPECT_EQ(built_req.query_string(), "x=kept");
                            if (cookies != 0) {
                                EXPECT_EQ(built_req.header("Cookie").value_or(""), cookies == 1 ? "a=1" : "a=1; b=2");
                            }
                        } else {
                            ++following_heads;
                            EXPECT_TRUE(id == 3 && head->request_view().path_ == "/next");
                        }
                        ruvia::http_response reply;
                        EXPECT_TRUE(submit_buffered_response(server, id, reply) == ruvia::http_submit_status::accepted);
                    } else if (const auto* end = event->message_end()) {
                        if (end->stream_id() == 1) {
                            ++first_ends;
                        } else if (end->stream_id() == 3) {
                            ++following_ends;
                        }
                    } else if (const auto* closed = event->stream_closed()) {
                        if (closed->stream_id() == 1 && closed->source() == ruvia::http_stream_close_source::local && closed->try_http2_error() == ruvia::http2_error_code::protocol_error) {
                            ++resets;
                        }
                    }
                }
                EXPECT_TRUE(first_heads == 1U);
                EXPECT_TRUE(first_ends == 1U);
                EXPECT_TRUE(resets == 0U);
                EXPECT_TRUE(following_heads == 1 && following_ends == 1 && !server.connection_error());
            }
        }
    }
}

TEST(Ruvia, http2_public_forwards_received_application_values_through_hpack) {
    const std::array cases{ruvia::http_header_view{"content-type", "not-a-media-type"}, ruvia::http_header_view{"origin", "https://example.test/path"}, ruvia::http_header_view{"access-control-request-method", "GET, POST"}, ruvia::http_header_view{"access-control-request-headers", "X-Good, Bad Header"}, ruvia::http_header_view{"content-encoding", ""}, ruvia::http_header_view{"content-encoding", ",,"}, ruvia::http_header_view{"content-encoding", ", gzip,, br,"}, ruvia::http_header_view{"content-encoding", ", unknown-coding,,"}};
    for (const auto& field : cases) {
        auto block = request_block("GET", "/");
        ruvia::test::hpack_encoder::encode_header(block, field.name(), field.value());
        auto wire = client_preface();
        append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 1, block);
        auto incoming = ruvia::http2_connection::server({});
        EXPECT_TRUE(incoming.feed(wire) == ruvia::http2_feed_status::accepted);
        auto event = incoming.next_event();
        auto* received_head = event ? event->request_head() : nullptr;
        EXPECT_TRUE(received_head != nullptr);
        if (!received_head) {
            continue;
        }
        const auto received_request = received_head->build_request();
        const auto received = received_request.header(field.name());
        EXPECT_TRUE(received == std::optional<std::string_view>{field.value()});
        if (!received) {
            continue;
        }
        const std::array fields{ruvia::http_header_view{field.name(), *received}};
        for (unsigned entry = 0; entry != 4; ++entry) {
            ruvia::test::output_relay relay;
            auto [client, upstream] = connected_peers(relay);
            const auto generated = submit_field_request(client, entry, fields, ruvia::http_request_field_source::generated);
            EXPECT_FALSE(generated.has_value());
            EXPECT_TRUE(!client.wants_write());
            const auto forwarded = submit_field_request(client, entry, fields, ruvia::http_request_field_source::forwarded);
            EXPECT_TRUE(forwarded.has_value());
            if (!forwarded) {
                continue;
            }
            EXPECT_EQ(*forwarded, std::uint32_t{1});
            relay.transfer(client, upstream);
            auto forwarded_event = upstream.next_event();
            auto* forwarded_head = forwarded_event ? forwarded_event->request_head() : nullptr;
            EXPECT_TRUE(forwarded_head != nullptr);
            if (forwarded_head) {
                EXPECT_EQ(forwarded_head->stream_id(), *forwarded);
                const auto request = forwarded_head->build_request();
                EXPECT_TRUE(request.header(field.name()) == received);
            }
            EXPECT_TRUE(!upstream.connection_error());
        }
    }
}

TEST(Ruvia, http2_public_forwarding_never_relaxes_owned_hop_by_hop_or_singleton_fields) {
    const std::array invalid{ruvia::http_header_view{"x-test", "ok\r\ninjected: yes"}, ruvia::http_header_view{"bad name", "value"}, ruvia::http_header_view{"host", "other.test"}, ruvia::http_header_view{"content-length", "0"}, ruvia::http_header_view{"expect", "100-continue"}, ruvia::http_header_view{"transfer-encoding", "chunked"}, ruvia::http_header_view{"connection", "upgrade"}, ruvia::http_header_view{"upgrade", ",websocket,"}, ruvia::http_header_view{"keep-alive", "timeout=5"}, ruvia::http_header_view{"proxy-connection", "keep-alive"}, ruvia::http_header_view{"te", ",trailers,"}, ruvia::http_header_view{"content-encoding", ",gzip;level=9,"}, ruvia::http_header_view{"content-encoding", ",bad coding,"}};
    for (unsigned entry = 0; entry != 4; ++entry) {
        ruvia::test::output_relay relay;
        auto [client, server] = connected_peers(relay);
        const auto reject = [&](std::span<const ruvia::http_header_view> fields, ruvia::http_request_field_source source) {
            const auto result = submit_field_request(client, entry, fields, source);
            EXPECT_FALSE(result.has_value());
            if (!result) {
                EXPECT_TRUE(result.error() == ruvia::http_submit_status::invalid_message);
            }
            EXPECT_TRUE(!client.wants_write());
        };
        for (const auto& field : invalid) {
            const std::array fields{field};
            reject(fields, ruvia::http_request_field_source::forwarded);
        }
        for (const auto& field : std::array{ruvia::http_header_view{"content-type", "invalid"}, ruvia::http_header_view{"origin", "invalid"}, ruvia::http_header_view{"access-control-request-method", "GET, POST"}, ruvia::http_header_view{"authorization", "Bearer token"}, ruvia::http_header_view{"user-agent", "agent"}, ruvia::http_header_view{"if-modified-since", "invalid"}, ruvia::http_header_view{"if-unmodified-since", "invalid"}}) {
            const std::array fields{field, field};
            reject(fields, ruvia::http_request_field_source::forwarded);
        }
        reject({}, static_cast<ruvia::http_request_field_source>(0xff));
        const std::array valid{ruvia::http_header_view{"content-encoding", ",gzip,,"}};
        const auto accepted = submit_field_request(client, entry, valid, ruvia::http_request_field_source::forwarded);
        EXPECT_TRUE(accepted.has_value() && *accepted == 1);
        relay.transfer(client, server);
        auto event = server.next_event();
        EXPECT_TRUE(event && event->request_head());
    }
}

TEST(Ruvia, http2_public_forwarded_options_content_keeps_missing_media_type) {
    for (const auto content : {ruvia::http_request_content_plan::known_length(1), ruvia::http_request_content_plan::streaming(1), ruvia::http_request_content_plan::streaming()}) {
        const auto incoming_wire = server_request_wire("x", "OPTIONS");
        auto incoming = ruvia::http2_connection::server({});
        EXPECT_TRUE(incoming.feed(incoming_wire) == ruvia::http2_feed_status::accepted);
        auto received = incoming.next_event();
        EXPECT_TRUE(received && received->request_head());
        std::string body;
        while (auto next = incoming.next_event()) {
            if (const auto* chunk = next->data()) {
                body.append(chunk->text());
            }
        }
        EXPECT_EQ(body, "x");
        ruvia::test::output_relay relay;
        auto [client, upstream] = connected_peers(relay);
        ruvia::http_request_head_view request{.method_ = "OPTIONS", .authority_ = "example.test", .content_ = content};
        const auto generated = client.submit_request_head(request);
        EXPECT_FALSE(generated.has_value());
        request.method_ = "TRACE";
        request.field_source_ = ruvia::http_request_field_source::forwarded;
        const auto trace = client.submit_request_head(request);
        EXPECT_FALSE(trace.has_value());
        EXPECT_TRUE(!client.wants_write());
        request.method_ = "OPTIONS";
        const auto forwarded = client.submit_request_head(request);
        EXPECT_TRUE(forwarded.has_value() && *forwarded == 1);
        if (!forwarded) {
            continue;
        }
        EXPECT_TRUE(client.submit_data(*forwarded, body, ruvia::http_stream_end::end_stream, 65535).status_ == ruvia::http_data_submit_status::complete);
        relay.transfer(client, upstream);
        auto event = upstream.next_event();
        auto* head = event ? event->request_head() : nullptr;
        EXPECT_TRUE(head != nullptr);
        if (head) {
            const auto forwarded_request = head->build_request();
            EXPECT_TRUE(!forwarded_request.header("content-type"));
        }
        bool ended = false;
        std::string forwarded_body;
        while (auto next = upstream.next_event()) {
            if (const auto* chunk = next->data()) {
                forwarded_body.append(chunk->text());
            }
            ended |= next->message_end() != nullptr;
        }
        EXPECT_TRUE(ended);
        EXPECT_EQ(forwarded_body, body);
        EXPECT_TRUE(!upstream.connection_error());
    }
}

TEST(Ruvia, http2_public_trace_zero_length_accepts_header_or_empty_data_endings) {
    for (const bool head_end : {false, true}) {
        auto wire = server_request_wire({}, "TRACE", {}, head_end);
        if (!head_end) {
            append_frame(wire, ruvia::http2_frame_type::data, 0x1, 1, {});
        }
        auto server = ruvia::http2_connection::server({});
        EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
        auto head = server.next_event();
        auto* request = head ? head->request_head() : nullptr;
        EXPECT_TRUE(request != nullptr);
        if (!request) {
            continue;
        }
        const auto built_req = request->build_request();
        EXPECT_EQ(built_req.method(), "TRACE");
        EXPECT_EQ(built_req.header("Content-Length").value_or(""), "0");
        const auto end = server.next_event();
        EXPECT_TRUE(end && end->message_end() && end->message_end()->stream_id() == 1);
        EXPECT_TRUE(!server.next_event());
        ruvia::http_response reply;
        EXPECT_TRUE(submit_buffered_response(server, 1, reply) == ruvia::http_submit_status::accepted);
    }
}

TEST(Ruvia, http2_public_known_empty_requests_never_wait_for_continue_or_send_content) {
    for (const std::string_view method : {"GET", "OPTIONS", "TRACE"}) {
        for (const bool streaming : {false, true}) {
            auto client = ruvia::http2_connection::client({});
            std::string wire(ruvia::test::drain_output(client));
            ruvia::http_request_head_view head{.method_ = method, .authority_ = "example.test", .content_ = streaming ? ruvia::http_request_content_plan::streaming(0) : ruvia::http_request_content_plan::known_length(0), .expectation_ = ruvia::http_client_request_expectation::continue_};
            const auto rejected = client.submit_request_head(head);
            EXPECT_TRUE(!rejected.has_value() && rejected.error() == ruvia::http_submit_status::invalid_message);
            EXPECT_TRUE(!client.wants_write());
            head.expectation_ = ruvia::http_client_request_expectation::none;
            const auto submitted = client.submit_request_head(head);
            EXPECT_TRUE(submitted.has_value() && *submitted == 1);
            if (!submitted.has_value()) {
                continue;
            }
            // A known empty head ended the stream: DATA is an ordering error.
            // A streaming zero stays open, and content beyond it is a value.
            if (streaming) {
                const auto overrun = client.submit_data(1, "x", ruvia::http_stream_end::keep_open, 65535);
                EXPECT_TRUE(overrun.status_ == ruvia::http_data_submit_status::invalid_message && overrun.consumed_bytes_ == 0);
            } else {
                EXPECT_TRUE(ruvia::test::throws_on([&] {
                    (void)client.submit_data(1, "x", ruvia::http_stream_end::keep_open, 65535);
                }));
            }
            if (streaming) {
                EXPECT_TRUE(client.submit_data(1, {}, ruvia::http_stream_end::end_stream, 65535).status_ == ruvia::http_data_submit_status::complete);
            }
            wire.append(ruvia::test::drain_output(client));
            auto server = ruvia::http2_connection::server({});
            EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
            auto request_event = server.next_event();
            auto* request = request_event ? request_event->request_head() : nullptr;
            EXPECT_TRUE(request != nullptr);
            if (!request) {
                continue;
            }
            const auto built_req = request->build_request();
            EXPECT_EQ(built_req.method(), method);
            EXPECT_TRUE(!built_req.header("Content-Type"));
            EXPECT_TRUE(!built_req.header("Expect"));
            EXPECT_TRUE(built_req.header("Content-Length") == (method == "TRACE" ? std::nullopt : std::optional<std::string_view>{"0"}));
            const auto end = server.next_event();
            EXPECT_TRUE(end && end->message_end() && end->message_end()->stream_id() == 1);
            EXPECT_TRUE(!server.next_event());
            ruvia::http_response reply;
            EXPECT_TRUE(submit_buffered_response(server, 1, reply) == ruvia::http_submit_status::accepted);
        }
    }
}

TEST(Ruvia, http2_public_options_without_content_type_preserves_body_and_following_stream) {
    for (const std::string_view body : {"", "abc"}) {
        for (const bool declared_length : {false, true}) {
            auto wire = client_preface();
            auto block = request_block("OPTIONS", "*");
            if (declared_length) {
                char length_buffer[20];
                const auto length_end = std::to_chars(length_buffer, length_buffer + sizeof(length_buffer), body.size()).ptr;
                const std::string_view length(length_buffer, length_end);
                ruvia::test::hpack_encoder::encode_header(block, "content-length", length);
            }
            append_header_section(wire, 1, block, false, true);
            append_frame(wire, ruvia::http2_frame_type::data, 0x1, 1, body);
            block.clear();
            append_request_fields(block, "GET", "/next");
            append_header_section(wire, 3, block, true, false);
            auto server = ruvia::http2_connection::server({});
            EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
            auto first = server.next_event();
            auto* options = first ? first->request_head() : nullptr;
            EXPECT_TRUE(options != nullptr);
            if (options == nullptr) {
                continue;
            }
            const auto built_options = options->build_request();
            EXPECT_EQ(built_options.method(), "OPTIONS");
            EXPECT_EQ(built_options.path(), "*");
            EXPECT_TRUE(!built_options.header("Content-Type"));
            if (!body.empty()) {
                auto data = server.next_event();
                auto* chunk = data ? data->data() : nullptr;
                EXPECT_TRUE(chunk && chunk->stream_id() == 1 && chunk->text() == body);
                if (chunk) {
                    (void)std::move(*chunk).take_credit();
                }
            }
            const auto end = server.next_event();
            EXPECT_TRUE(end && end->message_end() && end->message_end()->stream_id() == 1);
            auto next = server.next_event();
            auto* following = next ? next->request_head() : nullptr;
            EXPECT_TRUE(following && following->stream_id() == 3 && following->request_view().path_ == "/next");
            const auto next_end = server.next_event();
            EXPECT_TRUE(next_end && next_end->message_end() && next_end->message_end()->stream_id() == 3);
            EXPECT_TRUE(!server.connection_error());
            for (auto* request : {options, following}) {
                if (request) {
                    ruvia::http_response reply;
                    EXPECT_TRUE(submit_buffered_response(server, request->stream_id(), reply) == ruvia::http_submit_status::accepted);
                }
            }
        }
    }
}

TEST(Ruvia, http2_public_opaque_metadata_preserves_request_and_response_bodies) {
    for (const bool server_role : {true, false}) {
        for (const std::string_view field_name : {"content-type", "content-encoding", "origin", "access-control-request-method", "access-control-request-headers", "trailer"}) {
            for (const std::string_view value : {"", "not a media type", "text/plain; charset=\"unfinished"}) {
                std::string block;
                if (server_role) {
                    append_request_fields(block, "POST", "/");
                } else {
                    ruvia::test::hpack_encoder::encode_status(block, ruvia::http_status::ok);
                }
                ruvia::test::hpack_encoder::encode_header(block, field_name, value);
                ruvia::test::hpack_encoder::encode_header(block, "content-length", "3");
                ruvia::test::hpack_encoder::encode_header(block, "x-after", "kept");
                auto wire = server_role ? client_preface() : settings_frame();
                append_header_section(wire, 1, block, false, true);
                append_frame(wire, ruvia::http2_frame_type::data, 0x1, 1, "abc");
                auto connection = server_role ? ruvia::http2_connection::server({}) : ruvia::http2_connection::client({});
                if (!server_role) {
                    const auto submitted = connection.submit_request_head(ruvia::http_request_head_view{.authority_ = "example.test"});
                    EXPECT_TRUE(submitted.has_value());
                }
                EXPECT_TRUE(connection.feed(wire) == ruvia::http2_feed_status::accepted);
                auto head = connection.next_event();
                auto* request = head ? head->request_head() : nullptr;
                const auto* response = head ? head->response_head() : nullptr;
                EXPECT_TRUE(server_role ? request != nullptr : response != nullptr);
                if (server_role ? request == nullptr : response == nullptr) {
                    continue;
                }
                if (request != nullptr) {
                    const auto built_req = request->build_request();
                    EXPECT_TRUE(built_req.header(field_name) == std::optional<std::string_view>{value});
                    EXPECT_TRUE(built_req.header("x-after") == std::string_view("kept"));
                } else {
                    const auto fields = response->head().headers();
                    const auto metadata = std::find_if(fields.begin(), fields.end(), [field_name](const auto& field) {
                        return field.name() == field_name;
                    });
                    EXPECT_TRUE(metadata != fields.end() && metadata->value() == value);
                    const auto after = std::find_if(fields.begin(), fields.end(), [](const auto& field) {
                        return field.name() == "x-after";
                    });
                    EXPECT_TRUE(after != fields.end() && after->value() == "kept");
                }
                auto body = connection.next_event();
                auto* chunk = body ? body->data() : nullptr;
                EXPECT_TRUE(chunk != nullptr);
                if (chunk != nullptr) {
                    EXPECT_EQ(chunk->text(), "abc");
                    (void)std::move(*chunk).take_credit();
                }
                const auto end = connection.next_event();
                EXPECT_TRUE(end && end->message_end() && end->message_end()->stream_id() == 1);
                EXPECT_TRUE(!connection.connection_error());
                if (request != nullptr) {
                    ruvia::http_response reply;
                    EXPECT_TRUE(submit_buffered_response(connection, 1, reply) == ruvia::http_submit_status::accepted);
                }
            }
        }
    }
}

TEST(Ruvia, http2_public_sender_rejects_invalid_request_metadata) {
    for (const auto& [name, value] : {std::pair<std::string_view, std::string_view>{"origin", "https://app.example/path"}, {"access-control-request-method", "POST GET"}, {"access-control-request-headers", "x bad"}, {"trailer", "Content-Length"}, {"trailer", "bad field"}, {"trailer", "\"x-name\""}}) {
        EXPECT_TRUE(!http2_client_submits_field(name, value));
    }
    EXPECT_TRUE(http2_client_submits_field("origin", "https://app.example"));
    EXPECT_TRUE(http2_server_accepts_field("origin", "https://app.example"));
}

TEST(Ruvia, http2_public_completed_response_preserves_request_send_half_and_retires_credits) {
    for (const bool reset : {false, true}) {
        auto client = ruvia::http2_connection::client({});
        const auto request = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming(3)});
        EXPECT_TRUE(request.has_value());
        if (!request.has_value()) {
            return;
        }
        const auto id = *request;
        auto wire = client_response_wire("ok");
        EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
        std::optional<ruvia::http_received_data_credit> credit;
        bool ended = false;
        std::string received;
        while (auto event = client.next_event()) {
            if (auto* chunk = event->data()) {
                received.append(chunk->text());
                credit.emplace(std::move(*chunk).take_credit());
            }
            ended |= event->message_end() != nullptr;
        }
        EXPECT_EQ(received, "ok");
        EXPECT_TRUE(ended);
        if (!reset) {
            credit.reset();
        }
        EXPECT_TRUE(client.submit_data(id, "abc", ruvia::http_stream_end::keep_open, 65535).status_ == ruvia::http_data_submit_status::complete);
        if (reset) {
            EXPECT_TRUE(client.submit_reset(id, ruvia::http2_error_code::cancel) == ruvia::http_submit_status::accepted);
        } else {
            EXPECT_TRUE(client.finish_request(id) == ruvia::http_finish_status::accepted);
        }
        credit.reset();
        while (client.next_event()) {
        }
        EXPECT_TRUE(!client.connection_error());
    }
}

TEST(Ruvia, http2_public_upload_fin_between_response_headers_and_continuation_preserves_response) {
    auto client = ruvia::http2_connection::client();
    const auto upload = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming(0)});
    ASSERT_TRUE(upload);
    auto wire = settings_frame();
    std::string block;
    ruvia::test::hpack_encoder::encode_status(block, ruvia::http_status::ok);
    append_frame(wire, ruvia::http2_frame_type::headers, 0x1, *upload, block);
    ASSERT_EQ(client.feed(wire), ruvia::http2_feed_status::accepted);
    ASSERT_TRUE(client.header_block_in_progress());
    EXPECT_FALSE(client.next_event());

    ASSERT_EQ(client.finish_request(*upload), ruvia::http_finish_status::accepted);
    const auto sibling = client.submit_request_head(ruvia::http_request_head_view{.authority_ = "example.test"});
    ASSERT_TRUE(sibling);
    wire.clear();
    block.clear();
    ruvia::test::hpack_encoder::encode_header(block, "x-test", "continued");
    append_frame(wire, ruvia::http2_frame_type::continuation, 0x4, *upload, block);
    ASSERT_EQ(client.feed(wire), ruvia::http2_feed_status::accepted);
    const auto head = client.next_event();
    ASSERT_TRUE(head && head->response_head());
    EXPECT_EQ(head->response_head()->stream_id(), *upload);
    EXPECT_TRUE(head->response_head()->stream_ended());
    EXPECT_EQ(head->response_head()->head().header("x-test"), "continued");
    const auto end = client.next_event();
    ASSERT_TRUE(end && end->message_end());
    EXPECT_EQ(end->message_end()->stream_id(), *upload);
    EXPECT_EQ(client.stream_receive_status(*sibling), ruvia::http2_stream_receive_status::open);
}

TEST(Ruvia, http2_public_completed_response_keeps_unconsumed_request_suffix_retryable) {
    auto client = ruvia::http2_connection::client({});
    const auto request = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::known_length(65536)});
    EXPECT_TRUE(request.has_value());
    if (!request.has_value()) {
        return;
    }
    const auto id = *request;
    const std::string payload(65536, 'b');
    const auto submitted = client.submit_data(id, payload, ruvia::http_stream_end::end_stream, payload.size());
    EXPECT_TRUE(submitted.status_ == ruvia::http_data_submit_status::backpressured);
    EXPECT_EQ(submitted.consumed_bytes_, std::size_t{65535});
    std::string output;
    ruvia::test::drain_output(client, output);
    auto wire = client_response_wire({});
    EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
    bool ended = false;
    while (auto event = client.next_event()) {
        ended |= event->message_end() != nullptr;
    }
    EXPECT_TRUE(ended);
    EXPECT_EQ(client.pending_data_output_bytes(id), std::size_t{0});
    (void)ruvia::test::drain_output(client);
    wire.clear();
    const std::string_view increment("\0\0\0\1", 4);
    append_frame(wire, ruvia::http2_frame_type::window_update, 0, 0, increment);
    append_frame(wire, ruvia::http2_frame_type::window_update, 0, id, increment);
    EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
    EXPECT_TRUE(!client.wants_write());
    const auto retried = client.submit_data(id, std::string_view(payload).substr(submitted.consumed_bytes_), ruvia::http_stream_end::end_stream, 1);
    EXPECT_TRUE(retried.status_ == ruvia::http_data_submit_status::complete);
    EXPECT_EQ(retried.consumed_bytes_, std::size_t{1});
    EXPECT_EQ(client.pending_data_output_bytes(id), std::size_t{1});
    const auto final_output = ruvia::test::drain_output(client);
    const auto frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(final_output));
    EXPECT_TRUE(frame && frame->length_ == 1 && frame->stream_id_ == id && (frame->flags_ & 1U) != 0);
    EXPECT_EQ(final_output.size(), ruvia::http2_frame_header_bytes + 1);
}
