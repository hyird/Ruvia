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
using ruvia::test::http2::append_request_fields;
using ruvia::test::http2::client_preface;
using ruvia::test::http2::client_without_preface;
using ruvia::test::http2::connected_peers;
using ruvia::test::http2::next_frame;
using ruvia::test::http2::server_request_wire;
using ruvia::test::http2::server_without_preface;
using ruvia::test::http2::setting_payload;
using ruvia::test::http2::settings_frame;
using ruvia::test::http2::submit_buffered_response;
using ruvia::test::http2::take_request_head;
using ruvia::test::http2::take_upload_data;
using ruvia::test::http2::u32_bytes;

struct data_output_observations final {
    struct entry_type final {
        ruvia::http_stream_id stream_id_{};
        std::size_t payload_bytes_{};
    };
    std::array<entry_type, 4> entries_{};
    std::size_t count_{};
    bool overflow_{};

    static void observe(void* context, ruvia::http_stream_id stream_id, std::size_t payload_bytes) noexcept {
        auto& self = *static_cast<data_output_observations*>(context);
        if (self.count_ == self.entries_.size()) {
            self.overflow_ = true;
            return;
        }
        self.entries_[self.count_++] = {stream_id, payload_bytes};
    }
};

}  // namespace

TEST(Ruvia, http2_public_data_consumption_is_bounded_and_does_not_retain_input_suffixes) {
    for (const std::uint32_t window : {0U, 2U, 65535U}) {
        for (const std::size_t allowance : {std::size_t{0}, std::size_t{1}, std::size_t{6}}) {
            auto client = ruvia::http2_connection::client({});
            auto wire = settings_frame(setting_payload(ruvia::http2_setting_id::initial_window_size, window));
            EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
            const auto request = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(6)});
            EXPECT_TRUE(request.has_value());
            if (!request.has_value()) {
                continue;
            }
            const auto id = *request;
            (void)ruvia::test::drain_output(client);
            const auto expected_count = (std::min)({std::size_t{6}, static_cast<std::size_t>(window), allowance});
            ruvia::http_data_submit_result submitted{};
            {
                std::string input = "abcdef";
                submitted = client.submit_data(id, input, ruvia::http_stream_end::end_stream, allowance);
                input.assign(input.size(), 'x');
            }
            EXPECT_EQ(submitted.consumed_bytes_, expected_count);
            EXPECT_TRUE(submitted.status_ == (expected_count == 6 ? ruvia::http_data_submit_status::complete : ruvia::http_data_submit_status::backpressured));
            EXPECT_EQ(client.pending_data_output_bytes(id), expected_count);
            auto output = ruvia::test::drain_output(client);
            std::string expected(std::string_view("abcdef").substr(0, expected_count));
            if (expected_count != 6) {
                wire.clear();
                append_frame(wire, ruvia::http2_frame_type::window_update, 0, id, std::string_view("\0\0\0\6", 4));
                EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
                EXPECT_TRUE(!client.wants_write());
                EXPECT_EQ(client.pending_data_output_bytes(id), std::size_t{0});
                const std::string replacement(6 - expected_count, 'z');
                const auto retried = client.submit_data(id, replacement, ruvia::http_stream_end::end_stream, replacement.size());
                EXPECT_TRUE(retried.status_ == ruvia::http_data_submit_status::complete);
                EXPECT_EQ(retried.consumed_bytes_, replacement.size());
                expected.append(replacement);
                output.append(ruvia::test::drain_output(client));
            }
            std::string received;
            unsigned terminal_frames = 0;
            std::string_view remaining(output);
            while (!remaining.empty()) {
                const auto frame = next_frame(remaining);
                EXPECT_TRUE(frame && frame->is(ruvia::http2_frame_type::data));
                if (!frame) {
                    break;
                }
                received.append(frame->payload_);
                terminal_frames += (frame->header_.flags_ & 1U) != 0;
                if ((frame->header_.flags_ & 1U) != 0) {
                    EXPECT_EQ(received.size(), std::size_t{6});
                }
            }
            EXPECT_TRUE(remaining.empty());
            EXPECT_EQ(received, expected);
            EXPECT_EQ(terminal_frames, 1U);
            EXPECT_EQ(client.pending_data_output_bytes(id), std::size_t{0});
        }
    }
}

// One submission larger than SETTINGS_MAX_FRAME_SIZE leaves as several DATA
// frames. Every frame is owned before submit_data() returns, so releasing the
// caller's input changes no wire byte; only the last frame ends the stream.
TEST(Ruvia, http2_public_multi_frame_data_is_owned_before_submit_returns) {
    auto client = ruvia::http2_connection::client({});
    constexpr std::size_t body_size = 2 * ruvia::http2_default_max_frame_size + 7232;
    const auto request = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::known_length(body_size)});
    EXPECT_TRUE(request.has_value());
    if (!request.has_value()) {
        return;
    }
    const auto id = *request;
    (void)ruvia::test::drain_output(client);
    std::string expected(body_size, '\0');
    for (std::size_t index = 0; index < expected.size(); ++index) {
        expected[index] = static_cast<char>('a' + index % 26);
    }
    {
        std::string input = expected;
        const auto submitted = client.submit_data(id, input, ruvia::http_stream_end::end_stream, input.size());
        EXPECT_TRUE(submitted.status_ == ruvia::http_data_submit_status::complete);
        EXPECT_EQ(submitted.consumed_bytes_, body_size);
        input.assign(input.size(), 'x');
        std::string().swap(input);
    }
    EXPECT_EQ(client.pending_data_output_bytes(id), body_size);
    std::string output;
    const auto batch = client.drain_output_batch((std::numeric_limits<std::size_t>::max)(), output);
    EXPECT_TRUE(batch.status_ == ruvia::http2_output_batch_status::drained);
    std::string received;
    received.reserve(body_size);
    std::string_view remaining(output);
    while (!remaining.empty()) {
        const auto frame = next_frame(remaining);
        EXPECT_TRUE(frame && frame->is(ruvia::http2_frame_type::data) && frame->header_.stream_id_ == id);
        if (!frame) {
            break;
        }
        EXPECT_LE(frame->header_.length_, ruvia::http2_default_max_frame_size);
        EXPECT_EQ((frame->header_.flags_ & 1U) != 0, remaining.empty());
        received.append(frame->payload_);
    }
    EXPECT_TRUE(remaining.empty());
    EXPECT_TRUE(received == expected);
    EXPECT_EQ(client.pending_data_output_bytes(id), std::size_t{0});
    EXPECT_TRUE(!client.wants_write());
}

// RFC 9113 §6.9.1 permits sending an empty END_STREAM at zero window.
// Our nghttp2 sender waits for positive credit; neither submission form may
// commit the end twice or consume credit while blocked.
TEST(Ruvia, http2_public_empty_end_stream_waits_for_both_send_windows) {
    for (const bool finish : {false, true}) {
        auto client = ruvia::http2_connection::client();
        const auto filled_request = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(65535)});
        EXPECT_TRUE(filled_request.has_value());
        if (!filled_request.has_value()) {
            return;
        }
        const std::string filling(65535, 'f');
        const auto filled = client.submit_data(*filled_request, filling, ruvia::http_stream_end::end_stream, filling.size());
        EXPECT_TRUE(filled.status_ == ruvia::http_data_submit_status::complete);
        EXPECT_EQ(filled.consumed_bytes_, filling.size());
        auto wire = settings_frame(setting_payload(ruvia::http2_setting_id::initial_window_size, 0));
        EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
        const auto request = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming(0)});
        EXPECT_TRUE(request.has_value());
        if (!request.has_value()) {
            return;
        }
        const auto id = *request;
        (void)ruvia::test::drain_output(client);
        const auto end_stream = [&](bool sent) {
            if (finish) {
                EXPECT_TRUE(client.finish_request(id) == (sent ? ruvia::http_finish_status::accepted : ruvia::http_finish_status::backpressured));
                return;
            }
            const auto result = client.submit_data(id, {}, ruvia::http_stream_end::end_stream, 0);
            EXPECT_EQ(result.consumed_bytes_, std::size_t{0});
            EXPECT_TRUE(result.status_ == (sent ? ruvia::http_data_submit_status::complete : ruvia::http_data_submit_status::backpressured));
        };
        const auto credit = [&](ruvia::http_stream_id stream_id) {
            wire.clear();
            append_frame(wire, ruvia::http2_frame_type::window_update, 0, static_cast<std::uint32_t>(stream_id), std::string_view("\0\0\0\1", 4));
            EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
        };
        for (const ruvia::http_stream_id opened : {ruvia::http_stream_id{0}, id}) {
            const auto window = client.send_window_state(id);
            EXPECT_TRUE(window && (window->connection_window_ == 0 || window->stream_window_ == 0));
            end_stream(false);
            EXPECT_TRUE(!client.wants_write());
            EXPECT_TRUE(client.send_window_state(id).has_value());
            credit(opened);
        }
        end_stream(true);
        const auto output = ruvia::test::drain_output(client);
        const auto frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(output));
        EXPECT_TRUE(frame && frame->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data) && frame->length_ == 0 && frame->stream_id_ == id && (frame->flags_ & 1U) != 0);
        EXPECT_EQ(output.size(), ruvia::http2_frame_header_bytes);
        EXPECT_TRUE(ruvia::test::throws_on([&] {
            (void)client.submit_data(id, {}, ruvia::http_stream_end::end_stream, 0);
        }));
        EXPECT_TRUE(!client.wants_write());
    }
}

TEST(Ruvia, http2_public_data_validates_terminal_length_before_partial_consumption) {
    for (const std::size_t allowance : {std::size_t{0}, std::size_t{2}, std::size_t{8}}) {
        auto client = ruvia::http2_connection::client();
        const auto request = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(4)});
        EXPECT_TRUE(request.has_value());
        if (!request.has_value()) {
            continue;
        }
        const auto id = *request;
        (void)ruvia::test::drain_output(client);
        const auto before = client.send_window_state(id);
        for (const std::string_view invalid : {"abc", "abcde"}) {
            const auto rejected = client.submit_data(id, invalid, ruvia::http_stream_end::end_stream, allowance);
            EXPECT_TRUE(rejected.status_ == ruvia::http_data_submit_status::invalid_message && rejected.consumed_bytes_ == 0);
            EXPECT_TRUE(!client.wants_write());
            EXPECT_EQ(client.pending_data_output_bytes(id), std::size_t{0});
            const auto after = client.send_window_state(id);
            EXPECT_TRUE(before && after && before->connection_window_ == after->connection_window_ && before->stream_window_ == after->stream_window_);
        }
        const auto first = client.submit_data(id, "abcd", ruvia::http_stream_end::end_stream, 2);
        EXPECT_TRUE(first.status_ == ruvia::http_data_submit_status::backpressured);
        EXPECT_EQ(first.consumed_bytes_, std::size_t{2});
        EXPECT_EQ(client.pending_data_output_bytes(id), std::size_t{2});
        auto output = ruvia::test::drain_output(client);
        EXPECT_TRUE(client.submit_data(id, {}, ruvia::http_stream_end::end_stream, 0).status_ == ruvia::http_data_submit_status::invalid_message);
        EXPECT_TRUE(client.submit_data(id, "cde", ruvia::http_stream_end::end_stream, 0).status_ == ruvia::http_data_submit_status::invalid_message);
        EXPECT_TRUE(!client.wants_write());
        const auto second = client.submit_data(id, "cd", ruvia::http_stream_end::end_stream, 1);
        EXPECT_TRUE(second.status_ == ruvia::http_data_submit_status::backpressured);
        EXPECT_EQ(second.consumed_bytes_, std::size_t{1});
        const auto last = client.submit_data(id, "d", ruvia::http_stream_end::end_stream, 1);
        EXPECT_TRUE(last.status_ == ruvia::http_data_submit_status::complete);
        EXPECT_EQ(last.consumed_bytes_, std::size_t{1});
        output.append(ruvia::test::drain_output(client));
        std::string_view remaining(output);
        for (const auto payload : {std::string_view("ab"), std::string_view("c"), std::string_view("d")}) {
            const auto frame = next_frame(remaining);
            EXPECT_TRUE(frame && frame->header_.length_ == payload.size() && ((frame->header_.flags_ & 1U) != 0) == (payload == "d"));
            if (!frame) {
                break;
            }
            EXPECT_TRUE(frame->payload_ == payload);
        }
        EXPECT_TRUE(remaining.empty());
    }
}

TEST(Ruvia, http2_max_content_length_still_requires_the_exact_total) {
    auto client = ruvia::http2_connection::client();
    const auto request = client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length((std::numeric_limits<std::uint64_t>::max)())});
    ASSERT_TRUE(request);
    const auto short_offer = client.submit_data(*request, "a", ruvia::http_stream_end::end_stream);
    EXPECT_EQ(short_offer.status_, ruvia::http_data_submit_status::invalid_message);
    EXPECT_EQ(short_offer.consumed_bytes_, std::size_t{0});
    EXPECT_EQ(client.submit_data(*request, "a").consumed_bytes_, std::size_t{1});
    EXPECT_EQ(client.finish_request(*request), ruvia::http_finish_status::invalid_message);
}

TEST(Ruvia, http2_public_response_data_counts_only_consumed_bytes_toward_content_length) {
    for (const bool buffered : {false, true}) {
        auto server = ruvia::http2_connection::server();
        const auto wire = server_request_wire({}, "GET");
        EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
        auto request = server.next_event();
        auto* head = request ? request->request_head() : nullptr;
        EXPECT_TRUE(head != nullptr);
        if (head == nullptr) {
            continue;
        }
        EXPECT_TRUE(server.next_event()->message_end() != nullptr);
        ruvia::http_response response;
        if (buffered) {
            response.body("abcd");
            EXPECT_TRUE(server.submit_response_head(1, response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response)).has_value());
        } else {
            response.header("content-length", "4");
            EXPECT_TRUE(server.submit_streaming_response_head(1, std::move(response)).has_value());
        }
        (void)ruvia::test::drain_output(server);
        for (const std::string_view invalid : {"abc", "abcde"}) {
            EXPECT_TRUE(server.submit_data(1, invalid, ruvia::http_stream_end::end_stream, 2).status_ == ruvia::http_data_submit_status::invalid_message);
            EXPECT_TRUE(!server.wants_write());
            EXPECT_TRUE(server.send_window_state(1)->available_ == 65535);
        }
        const auto first = server.submit_data(1, "abcd", ruvia::http_stream_end::end_stream, 2);
        EXPECT_TRUE(first.status_ == ruvia::http_data_submit_status::backpressured);
        EXPECT_EQ(first.consumed_bytes_, std::size_t{2});
        EXPECT_EQ(server.pending_data_output_bytes(1), std::size_t{2});
        const auto prefix = ruvia::test::drain_output(server);
        const auto prefix_frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(prefix));
        EXPECT_TRUE(prefix_frame && prefix_frame->length_ == 2 && (prefix_frame->flags_ & 1U) == 0);
        EXPECT_TRUE(std::string_view(prefix).substr(ruvia::http2_frame_header_bytes) == "ab");
        const auto trailers = ruvia::validate_http_response_trailers(std::span<const ruvia::http_header_view>{});
        EXPECT_TRUE(server.finish_response(1, trailers) == ruvia::http_finish_status::invalid_message);
        EXPECT_TRUE(!server.wants_write());
        const auto final = server.submit_data(1, "cd", ruvia::http_stream_end::end_stream, 2);
        EXPECT_TRUE(final.status_ == ruvia::http_data_submit_status::complete);
        EXPECT_EQ(final.consumed_bytes_, std::size_t{2});
        EXPECT_EQ(server.pending_data_output_bytes(1), std::size_t{2});
        const auto suffix = ruvia::test::drain_output(server);
        const auto suffix_frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(suffix));
        EXPECT_TRUE(suffix_frame && suffix_frame->length_ == 2 && (suffix_frame->flags_ & 1U) != 0);
        EXPECT_TRUE(std::string_view(suffix).substr(ruvia::http2_frame_header_bytes) == "cd");
    }
}

TEST(Ruvia, http2_public_expectation_gate_does_not_consume_or_retain_data) {
    for (const bool timeout_release : {false, true}) {
        auto client = ruvia::http2_connection::client();
        const auto request = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(4), .expectation_ = ruvia::http_client_request_expectation::continue_});
        EXPECT_TRUE(request.has_value());
        if (!request.has_value()) {
            continue;
        }
        const auto id = *request;
        (void)ruvia::test::drain_output(client);
        {
            const std::string input = "body";
            const auto pending = client.submit_data(id, input, ruvia::http_stream_end::end_stream, input.size());
            EXPECT_TRUE(pending.status_ == ruvia::http_data_submit_status::expectation_pending);
            EXPECT_EQ(pending.consumed_bytes_, std::size_t{0});
        }
        EXPECT_EQ(client.pending_data_output_bytes(id), std::size_t{0});
        EXPECT_TRUE(!client.wants_write());
        if (timeout_release) {
            EXPECT_EQ(client.release_request_content(id), ruvia::http_request_content_release_status::released);
            EXPECT_EQ(client.release_request_content(id), ruvia::http_request_content_release_status::not_pending);
        } else {
            auto wire = settings_frame();
            std::string block;
            ruvia::test::hpack_encoder::encode_header(block, ":status", "100");
            append_frame(wire, ruvia::http2_frame_type::headers, 0x4, id, block);
            EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
            while (client.next_event()) {
            }
            (void)ruvia::test::drain_output(client);
        }
        EXPECT_EQ(client.pending_data_output_bytes(id), std::size_t{0});
        const auto retried = client.submit_data(id, "next", ruvia::http_stream_end::end_stream, 4);
        EXPECT_TRUE(retried.status_ == ruvia::http_data_submit_status::complete);
        EXPECT_EQ(retried.consumed_bytes_, std::size_t{4});
        const auto output = ruvia::test::drain_output(client);
        const auto frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(output));
        EXPECT_TRUE(frame && frame->length_ == 4 && (frame->flags_ & 1U) != 0);
        EXPECT_TRUE(std::string_view(output).substr(ruvia::http2_frame_header_bytes) == "next");
    }
}

TEST(Ruvia, http2_public_final_response_abandons_expected_upload_without_throwing) {
    ruvia::test::output_relay relay;
    auto [client, server] = connected_peers(relay);

    const auto request = client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(4), .expectation_ = ruvia::http_client_request_expectation::continue_});
    ASSERT_TRUE(request.has_value());
    const auto id = *request;
    relay.transfer(client, server);
    const auto upload = server.next_event();
    ASSERT_TRUE(upload && upload->request_head());
    EXPECT_EQ(client.submit_data(id, "body", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::expectation_pending);

    ruvia::http_response reply;
    reply.status(ruvia::http_status::expectation_failed);
    reply.body("rejected");
    ASSERT_EQ(submit_buffered_response(server, id, reply), ruvia::http_submit_status::accepted);
    relay.transfer(server, client);

    const auto rejected = client.submit_data(id, "body", ruvia::http_stream_end::end_stream);
    EXPECT_EQ(rejected.status_, ruvia::http_data_submit_status::closed);
    EXPECT_EQ(rejected.consumed_bytes_, 0U);
    EXPECT_EQ(client.finish_request(id), ruvia::http_finish_status::closed);
    EXPECT_EQ(client.finish_stream(id), ruvia::http_finish_status::closed);
    EXPECT_FALSE(client.wants_write());
    EXPECT_EQ(client.available_request_streams(1), 0U);

    ASSERT_EQ(client.submit_reset(id, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
    EXPECT_EQ(client.available_request_streams(1), 1U);
    const auto head = client.next_event();
    ASSERT_TRUE(head && head->response_head());
    EXPECT_EQ(head->response_head()->request_content_signal(), ruvia::http_client_request_content_signal::exchange_complete);
    const auto data = client.next_event();
    ASSERT_TRUE(data && data->data());
    EXPECT_EQ(data->data()->text(), "rejected");
    const auto end = client.next_event();
    ASSERT_TRUE(end && end->message_end());
    EXPECT_EQ(end->message_end()->stream_id(), id);
    EXPECT_FALSE(client.next_event());

    relay.transfer(client, server);
    const auto closed = server.next_event();
    ASSERT_TRUE(closed && closed->stream_closed());
    EXPECT_EQ(closed->stream_closed()->stream_id(), id);
    EXPECT_EQ(closed->stream_closed()->try_http2_error(), ruvia::http2_error_code::cancel);
    EXPECT_EQ(closed->stream_closed()->source(), ruvia::http_stream_close_source::peer);
}

TEST(Ruvia, http2_public_reset_and_goaway_discard_no_caller_owned_suffix) {
    for (const bool goaway : {false, true}) {
        auto client = ruvia::http2_connection::client();
        const auto request = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(4)});
        EXPECT_TRUE(request.has_value());
        if (!request.has_value()) {
            continue;
        }
        const auto id = *request;
        (void)ruvia::test::drain_output(client);
        const auto submitted = client.submit_data(id, "body", ruvia::http_stream_end::end_stream, 2);
        EXPECT_TRUE(submitted.status_ == ruvia::http_data_submit_status::backpressured);
        EXPECT_EQ(submitted.consumed_bytes_, std::size_t{2});
        (void)ruvia::test::drain_output(client);
        auto wire = settings_frame();
        if (goaway) {
            append_frame(wire, ruvia::http2_frame_type::goaway, 0, 0, std::string_view("\0\0\0\0\0\0\0\0", 8));
        } else {
            append_frame(wire, ruvia::http2_frame_type::rst_stream, 0, id, std::string_view("\0\0\0\10", 4));
        }
        EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
        bool closed = false;
        while (auto event = client.next_event()) {
            closed |= goaway ? event->request_unprocessed() != nullptr : event->stream_closed() != nullptr;
        }
        EXPECT_TRUE(closed);
        EXPECT_TRUE(client.stream_aborted(id));
        (void)ruvia::test::drain_output(client);
        const auto retry = client.submit_data(id, "dy", ruvia::http_stream_end::end_stream, 2);
        EXPECT_TRUE(retry.status_ == ruvia::http_data_submit_status::closed);
        EXPECT_EQ(retry.consumed_bytes_, std::size_t{0});
        EXPECT_EQ(client.pending_data_output_bytes(id), std::size_t{0});
        EXPECT_TRUE(!client.wants_write());
    }
}

// Window-clamped DATA is serialized completely within each submission, so
// streams keep their submission order and both send windows stay exact.
TEST(Ruvia, http2_public_window_clamped_data_preserves_stream_order_and_windows) {
    {
        auto client = ruvia::http2_connection::client({});
        std::string wire;
        const auto set_window = [&](std::uint32_t size) {
            wire.clear();
            append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, setting_payload(ruvia::http2_setting_id::initial_window_size, size));
            EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
        };
        set_window(0);
        const std::array bodies{std::string(4097, 'a'), std::string(1024, 'b'), std::string(8192, 'd')};
        for (std::size_t i = 0; i < bodies.size(); ++i) {
            const auto request = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(bodies[i].size())});
            EXPECT_TRUE(request.has_value());
            const auto id = static_cast<std::uint32_t>(2 * i + 1);
            const auto blocked = client.submit_data(id, bodies[i], ruvia::http_stream_end::end_stream, bodies[i].size());
            EXPECT_TRUE(blocked.status_ == ruvia::http_data_submit_status::backpressured);
            EXPECT_EQ(blocked.consumed_bytes_, std::size_t{0});
        }
        {
            std::string discarded;
            ruvia::test::drain_output(client, discarded);
        }
        std::vector<std::uint32_t> frame_order;
        std::array<std::string, 3> received;
        std::array<unsigned, 3> terminal_frames{};
        const auto collect = [&] {
            const auto output = ruvia::test::drain_output(client);
            std::string_view remaining(output);
            while (!remaining.empty()) {
                const auto frame = next_frame(remaining);
                EXPECT_TRUE(frame.has_value());
                if (!frame) {
                    break;
                }
                if (frame->is(ruvia::http2_frame_type::data)) {
                    const auto index = (frame->header_.stream_id_ - 1) / 2;
                    EXPECT_TRUE(index < received.size());
                    if (index < received.size()) {
                        frame_order.push_back(frame->header_.stream_id_);
                        received[index].append(frame->payload_);
                        terminal_frames[index] += (frame->header_.flags_ & 1U) != 0;
                    }
                }
            }
        };
        set_window(4096);
        collect();
        EXPECT_TRUE(frame_order.empty());
        std::array<std::size_t, 3> consumed{};
        const auto first = client.submit_data(1, bodies[0], ruvia::http_stream_end::end_stream, 4096);
        consumed[0] = first.consumed_bytes_;
        EXPECT_TRUE(first.status_ == ruvia::http_data_submit_status::backpressured);
        EXPECT_EQ(consumed[0], std::size_t{4096});
        for (std::size_t i = 1; i < bodies.size(); ++i) {
            const auto result = client.submit_data(static_cast<std::uint32_t>(2 * i + 1), bodies[i], ruvia::http_stream_end::end_stream, 4096);
            consumed[i] = result.consumed_bytes_;
            EXPECT_TRUE(result.status_ == (i == 1 ? ruvia::http_data_submit_status::complete : ruvia::http_data_submit_status::backpressured));
        }
        collect();
        EXPECT_EQ(consumed[1], std::size_t{1024});
        EXPECT_EQ(consumed[2], std::size_t{4096});
        set_window(8192);
        collect();
        EXPECT_TRUE((frame_order == std::vector<std::uint32_t>{1, 3, 5}));
        for (const std::size_t i : {std::size_t{0}, std::size_t{2}}) {
            const auto suffix = std::string_view(bodies[i]).substr(consumed[i]);
            const auto result = client.submit_data(static_cast<std::uint32_t>(2 * i + 1), suffix, ruvia::http_stream_end::end_stream, suffix.size());
            EXPECT_TRUE(result.status_ == ruvia::http_data_submit_status::complete);
            EXPECT_EQ(result.consumed_bytes_, suffix.size());
            consumed[i] += result.consumed_bytes_;
        }
        collect();
        EXPECT_TRUE((frame_order == std::vector<std::uint32_t>{1, 3, 5, 1, 5}));
        for (std::size_t i = 0; i < bodies.size(); ++i) {
            const auto id = static_cast<std::uint32_t>(2 * i + 1);
            EXPECT_TRUE(received[i] == bodies[i]);
            EXPECT_EQ(terminal_frames[i], 1U);
            EXPECT_EQ(consumed[i], bodies[i].size());
            const auto window = client.send_window_state(id);
            EXPECT_TRUE(window && window->connection_window_ == 52222 && window->stream_window_ == static_cast<std::int32_t>(8192 - bodies[i].size()));
        }
    }
}

TEST(Ruvia, http2_public_reduced_initial_window_keeps_debt_until_positive) {
    auto client = ruvia::http2_connection::client();
    const auto set_initial_window = [&](std::uint32_t size) {
        const auto wire = settings_frame(setting_payload(ruvia::http2_setting_id::initial_window_size, size));
        return client.feed(wire);
    };
    ASSERT_EQ(set_initial_window(8), ruvia::http2_feed_status::accepted);
    const auto first = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(8)});
    const auto second = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(2)});
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    const auto first_id = *first;
    const auto second_id = *second;
    const auto prefix = client.submit_data(first_id, "abcdef", ruvia::http_stream_end::keep_open, 6);
    ASSERT_EQ(prefix.status_, ruvia::http_data_submit_status::complete);
    ASSERT_EQ(prefix.consumed_bytes_, std::size_t{6});
    (void)ruvia::test::drain_output(client);

    // RFC 9113 §6.9.2: this reduction leaves the first stream at -2
    // while its peer can still receive 4 bytes on the other stream.
    ASSERT_EQ(set_initial_window(4), ruvia::http2_feed_status::accepted);
    const auto ack_bytes = ruvia::test::drain_output(client);
    const auto ack = ruvia::parse_http2_frame_header(ruvia::as_bytes(ack_bytes));
    ASSERT_TRUE(ack);
    EXPECT_EQ(ack->type_, static_cast<std::uint8_t>(ruvia::http2_frame_type::settings));
    EXPECT_EQ(ack->flags_, 1);
    EXPECT_EQ(ack_bytes.size(), ruvia::http2_frame_header_bytes);
    const auto parallel_window = client.send_window_state(second_id);
    ASSERT_TRUE(parallel_window);
    EXPECT_EQ(parallel_window->available_, 4u);
    EXPECT_EQ(parallel_window->connection_window_, 65535 - 6);

    const auto send_suffix = [&] {
        return client.submit_data(first_id, "gh", ruvia::http_stream_end::end_stream, 2);
    };
    const auto return_two_bytes = [&] {
        std::string wire;
        append_frame(wire, ruvia::http2_frame_type::window_update, 0, first_id, std::string_view("\0\0\0\2", 4));
        return client.feed(wire);
    };
    // Consuming two already-sent bytes repays the debt without permitting DATA.
    ASSERT_EQ(return_two_bytes(), ruvia::http2_feed_status::accepted);
    const auto blocked = send_suffix();
    ASSERT_EQ(blocked.status_, ruvia::http_data_submit_status::backpressured);
    EXPECT_EQ(blocked.consumed_bytes_, std::size_t{0});
    EXPECT_FALSE(client.wants_write());

    const auto parallel = client.submit_data(second_id, "ij", ruvia::http_stream_end::end_stream, 2);
    ASSERT_EQ(parallel.status_, ruvia::http_data_submit_status::complete);
    EXPECT_EQ(parallel.consumed_bytes_, std::size_t{2});
    ASSERT_EQ(return_two_bytes(), ruvia::http2_feed_status::accepted);
    const auto resumed = send_suffix();
    ASSERT_EQ(resumed.status_, ruvia::http_data_submit_status::complete);
    EXPECT_EQ(resumed.consumed_bytes_, std::size_t{2});

    const auto output = ruvia::test::drain_output(client);
    std::string_view frames(output);
    for (const auto& [id, content] : {std::pair{second_id, std::string_view("ij")}, std::pair{first_id, std::string_view("gh")}}) {
        const auto frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(frames));
        ASSERT_TRUE(frame);
        EXPECT_EQ(frame->type_, static_cast<std::uint8_t>(ruvia::http2_frame_type::data));
        EXPECT_EQ(frame->stream_id_, id);
        EXPECT_EQ(frame->flags_, 1);
        ASSERT_EQ(frame->length_, content.size());
        EXPECT_EQ(frames.substr(ruvia::http2_frame_header_bytes, frame->length_), content);
        ASSERT_GE(frames.size(), ruvia::http2_frame_header_bytes + frame->length_);
        frames.remove_prefix(ruvia::http2_frame_header_bytes + frame->length_);
    }
    EXPECT_TRUE(frames.empty());
}

TEST(Ruvia, http2_public_returned_credit_restores_stream_and_connection_windows_independently) {
    constexpr std::size_t frame_size = ruvia::http2_default_max_frame_size;
    constexpr std::size_t stream_window = 2 * frame_size;
    auto client = ruvia::http2_connection::client();
    auto server = ruvia::http2_connection::server({.initial_window_size_ = stream_window});
    const auto server_settings = ruvia::test::drain_output(server);
    ASSERT_EQ(client.feed(server_settings), ruvia::http2_feed_status::accepted);
    const auto open_upload = [&](std::size_t length) {
        return client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(length)});
    };
    const auto first = open_upload(stream_window + 1);
    const auto second = open_upload(stream_window);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    const auto first_id = *first;
    const auto second_id = *second;
    const auto request_heads = ruvia::test::drain_output(client);
    ASSERT_EQ(server.feed(request_heads), ruvia::http2_feed_status::accepted);
    for (const auto id : {first_id, second_id}) {
        const auto head = server.next_event();
        ASSERT_TRUE(head && head->request_head());
        EXPECT_EQ(head->request_head()->stream_id(), id);
    }
    ASSERT_FALSE(server.next_event());
    const auto settings_ack = ruvia::test::drain_output(server);
    ASSERT_EQ(client.feed(settings_ack), ruvia::http2_feed_status::accepted);

    std::string first_body(stream_window + 1, 'a');
    first_body.back() = 'x';
    std::string second_body(stream_window, 'b');
    second_body.back() = 'y';
    const auto submit = [&](ruvia::http_stream_id id, std::string_view bytes) {
        return client.submit_data(id, bytes, ruvia::http_stream_end::end_stream, bytes.size());
    };
    const auto first_prefix = submit(first_id, first_body);
    ASSERT_EQ(first_prefix.status_, ruvia::http_data_submit_status::backpressured);
    ASSERT_EQ(first_prefix.consumed_bytes_, stream_window);
    const auto second_prefix = submit(second_id, second_body);
    ASSERT_EQ(second_prefix.status_, ruvia::http_data_submit_status::backpressured);
    ASSERT_EQ(second_prefix.consumed_bytes_, stream_window - 1);
    const auto prefixes = ruvia::test::drain_output(client);
    ASSERT_EQ(server.feed(prefixes), ruvia::http2_feed_status::accepted);
    std::optional<ruvia::http_received_data_credit> first_credit;
    std::optional<ruvia::http_received_data_credit> second_credit;
    ASSERT_NO_FATAL_FAILURE(take_upload_data(server, first_id, std::string_view(first_body).substr(0, first_prefix.consumed_bytes_), ruvia::http_stream_end::keep_open, first_credit));
    ASSERT_NO_FATAL_FAILURE(take_upload_data(server, second_id, std::string_view(second_body).substr(0, second_prefix.consumed_bytes_), ruvia::http_stream_end::keep_open, second_credit));
    ASSERT_FALSE(server.next_event());

    const auto first_blocked = client.send_window_state(first_id);
    const auto second_blocked = client.send_window_state(second_id);
    ASSERT_TRUE(first_blocked && second_blocked);
    EXPECT_EQ(first_blocked->connection_window_, 0);
    EXPECT_EQ(first_blocked->stream_window_, 0);
    EXPECT_EQ(second_blocked->stream_window_, 1);
    const auto first_suffix = std::string_view(first_body).substr(first_prefix.consumed_bytes_);
    const auto second_suffix = std::string_view(second_body).substr(second_prefix.consumed_bytes_);
    for (const auto& [id, suffix] : {std::pair{first_id, first_suffix}, std::pair{second_id, second_suffix}}) {
        const auto blocked = submit(id, suffix);
        EXPECT_EQ(blocked.status_, ruvia::http_data_submit_status::backpressured);
        EXPECT_EQ(blocked.consumed_bytes_, 0u);
    }
    EXPECT_FALSE(client.wants_write());

    // Consuming only the first upload makes shared capacity available to both
    // senders, but must not replenish the second upload's own stream window.
    first_credit.reset();
    const auto returned_credit = ruvia::test::drain_output(server);
    ASSERT_EQ(client.feed(returned_credit), ruvia::http2_feed_status::accepted);
    const auto first_ready = client.send_window_state(first_id);
    const auto second_ready = client.send_window_state(second_id);
    ASSERT_TRUE(first_ready && second_ready);
    EXPECT_GT(first_ready->stream_window_, 0);
    EXPECT_LE(first_ready->stream_window_, static_cast<std::int32_t>(stream_window));
    EXPECT_EQ(second_ready->stream_window_, second_blocked->stream_window_);
    EXPECT_EQ(second_ready->connection_window_, first_ready->connection_window_);
    EXPECT_GE(first_ready->connection_window_, 2);
    EXPECT_LE(first_ready->connection_window_, static_cast<std::int32_t>(stream_window));
    for (const auto& [id, suffix] : {std::pair{second_id, second_suffix}, std::pair{first_id, first_suffix}}) {
        const auto resumed = submit(id, suffix);
        EXPECT_EQ(resumed.status_, ruvia::http_data_submit_status::complete);
        EXPECT_EQ(resumed.consumed_bytes_, suffix.size());
    }
    const auto suffixes = ruvia::test::drain_output(client);
    ASSERT_EQ(server.feed(suffixes), ruvia::http2_feed_status::accepted);
    for (const auto& [id, suffix] : {std::pair{second_id, second_suffix}, std::pair{first_id, first_suffix}}) {
        const auto chunk = server.next_event();
        ASSERT_TRUE(chunk && chunk->data());
        EXPECT_EQ(chunk->data()->stream_id(), id);
        EXPECT_EQ(chunk->data()->text(), suffix);
        const auto end = server.next_event();
        ASSERT_TRUE(end && end->message_end());
        EXPECT_EQ(end->message_end()->stream_id(), id);
    }
    EXPECT_FALSE(server.next_event());
}

TEST(Ruvia, http2_public_credit_survives_receiving_fin_and_closing_stream) {
    constexpr std::uint32_t connection_capacity = 65535;
    constexpr std::size_t prefix_size = 48 * 1024;
    constexpr std::size_t tail_size = 8 * 1024;
    const std::string first_prefix(prefix_size, 'a');
    const std::string first_tail(tail_size, 'z');
    const std::string second_prefix(connection_capacity - prefix_size - tail_size, 'b');
    constexpr std::string_view second_tail = "!";
    constexpr auto keep_open = ruvia::http_stream_end::keep_open;
    constexpr auto fin = ruvia::http_stream_end::end_stream;

    for (const bool close_before_prefix_release : {false, true}) {
        SCOPED_TRACE(close_before_prefix_release);
        auto client = ruvia::http2_connection::client({.initial_window_size_ = connection_capacity});
        auto server = ruvia::http2_connection::server({.initial_window_size_ = connection_capacity});
        const auto settings = ruvia::test::drain_output(server);
        ASSERT_EQ(client.feed(settings), ruvia::http2_feed_status::accepted);
        const auto open_upload = [&](std::size_t size) {
            return client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(size)});
        };
        const auto first = open_upload(first_prefix.size() + first_tail.size());
        const auto second = open_upload(second_prefix.size() + second_tail.size());
        ASSERT_TRUE(first.has_value());
        ASSERT_TRUE(second.has_value());
        const auto first_id = *first;
        const auto second_id = *second;
        const auto requests = ruvia::test::drain_output(client);
        ASSERT_EQ(server.feed(requests), ruvia::http2_feed_status::accepted);
        for (const auto id : {first_id, second_id}) {
            const auto head = server.next_event();
            ASSERT_TRUE(head && head->request_head());
            EXPECT_EQ(head->request_head()->stream_id(), id);
        }
        ASSERT_FALSE(server.next_event());

        std::optional<ruvia::http_received_data_credit> first_prefix_credit;
        std::optional<ruvia::http_received_data_credit> first_tail_credit;
        std::optional<ruvia::http_received_data_credit> second_credit;
        const auto deliver = [&](ruvia::http_stream_id id, std::string_view bytes, ruvia::http_stream_end end, std::optional<ruvia::http_received_data_credit>& credit) {
            const auto data = client.submit_data(id, bytes, end, bytes.size());
            ASSERT_EQ(data.status_, ruvia::http_data_submit_status::complete);
            ASSERT_EQ(data.consumed_bytes_, bytes.size());
            const auto wire = ruvia::test::drain_output(client);
            ASSERT_EQ(server.feed(wire), ruvia::http2_feed_status::accepted);
            ASSERT_NO_FATAL_FAILURE(take_upload_data(server, id, bytes, end, credit));
            ASSERT_FALSE(server.next_event());
        };
        ASSERT_NO_FATAL_FAILURE(deliver(first_id, first_prefix, keep_open, first_prefix_credit));
        ASSERT_NO_FATAL_FAILURE(deliver(second_id, second_prefix, keep_open, second_credit));
        ASSERT_NO_FATAL_FAILURE(deliver(first_id, first_tail, fin, first_tail_credit));

        const auto close_first = [&] {
            const ruvia::http_response response;
            ASSERT_EQ(submit_buffered_response(server, first_id, response), ruvia::http_submit_status::accepted);
            const auto wire = ruvia::test::drain_output(server);
            ASSERT_EQ(client.feed(wire), ruvia::http2_feed_status::accepted);
            const auto head = client.next_event();
            ASSERT_TRUE(head && head->response_head());
            EXPECT_EQ(head->response_head()->stream_id(), first_id);
            const auto end = client.next_event();
            ASSERT_TRUE(end && end->message_end());
            EXPECT_EQ(end->message_end()->stream_id(), first_id);
            EXPECT_FALSE(client.send_window_state(first_id));
        };

        const auto while_held = ruvia::test::drain_output(server);
        ASSERT_EQ(client.feed(while_held), ruvia::http2_feed_status::accepted);
        // END_STREAM does not return held credit. The second upload has
        // stream space but no shared capacity.
        const auto blocked = client.send_window_state(second_id);
        ASSERT_TRUE(blocked);
        EXPECT_EQ(blocked->connection_window_, 0);
        EXPECT_EQ(blocked->stream_window_, static_cast<std::int32_t>(connection_capacity - second_prefix.size()));
        const auto attempt = client.submit_data(second_id, second_tail, fin, second_tail.size());
        EXPECT_EQ(attempt.status_, ruvia::http_data_submit_status::backpressured);
        EXPECT_EQ(attempt.consumed_bytes_, 0u);

        auto before_release = blocked;
        std::size_t released_bytes = 0;
        if (close_before_prefix_release) {
            // Make the large prefix the last token on a fully closed stream.
            first_tail_credit.reset();
            released_bytes = tail_size;
            ASSERT_NO_FATAL_FAILURE(close_first());
            before_release = client.send_window_state(second_id);
            ASSERT_TRUE(before_release);
            EXPECT_LE(before_release->connection_window_, static_cast<std::int32_t>(released_bytes));
            EXPECT_EQ(before_release->stream_window_, blocked->stream_window_);
        }

        // After FIN, returning the prefix must restore shared capacity even if
        // both halves have closed. The grant cannot include any held data.
        first_prefix_credit.reset();
        released_bytes += prefix_size;
        const auto returned_prefix = ruvia::test::drain_output(server);
        ASSERT_EQ(client.feed(returned_prefix), ruvia::http2_feed_status::accepted);
        const auto ready = client.send_window_state(second_id);
        ASSERT_TRUE(ready);
        EXPECT_GT(ready->connection_window_, before_release->connection_window_);
        EXPECT_LE(ready->connection_window_, static_cast<std::int32_t>(released_bytes));
        EXPECT_EQ(ready->stream_window_, blocked->stream_window_);
        ASSERT_NO_FATAL_FAILURE(deliver(second_id, second_tail, fin, second_credit));
        if (!close_before_prefix_release) {
            ASSERT_NO_FATAL_FAILURE(close_first());
            const auto while_tail_held = client.send_window_state(second_id);
            ASSERT_TRUE(while_tail_held);
            EXPECT_LE(while_tail_held->connection_window_, static_cast<std::int32_t>(released_bytes - second_tail.size()));
            first_tail_credit.reset();
            released_bytes += tail_size;
        }

        const auto returned_tail = ruvia::test::drain_output(server);
        ASSERT_EQ(client.feed(returned_tail), ruvia::http2_feed_status::accepted);
        const auto after_tail = client.send_window_state(second_id);
        ASSERT_TRUE(after_tail);
        EXPECT_GE(after_tail->connection_window_, ready->connection_window_ - 1);
        EXPECT_LE(after_tail->connection_window_, static_cast<std::int32_t>(released_bytes - second_tail.size()));
        EXPECT_EQ(after_tail->stream_window_, ready->stream_window_ - 1);
        EXPECT_FALSE(client.connection_error());
        EXPECT_FALSE(server.connection_error());
    }
}

TEST(Ruvia, http2_public_accepts_empty_end_stream_without_stream_credit) {
    auto server = ruvia::http2_connection::server({.initial_window_size_ = 0});
    (void)ruvia::test::drain_output(server);
    auto wire = server_request_wire({}, "POST", {}, false);
    append_frame(wire, ruvia::http2_frame_type::settings, 0x1, 0, {});
    ASSERT_EQ(server.feed(wire), ruvia::http2_feed_status::accepted);
    const auto head = server.next_event();
    ASSERT_TRUE(head && head->request_head());
    ASSERT_TRUE(head->request_head()->snapshot().body_open_);
    ASSERT_FALSE(server.next_event());

    // A peer may end a stream without waiting for any WINDOW_UPDATE.
    std::string end_frame;
    append_frame(end_frame, ruvia::http2_frame_type::data, 0x1, 1, {});
    ASSERT_EQ(server.feed(end_frame), ruvia::http2_feed_status::accepted);
    const auto end = server.next_event();
    ASSERT_TRUE(end && end->message_end());
    EXPECT_EQ(end->message_end()->stream_id(), 1u);
    EXPECT_FALSE(server.next_event());
}

TEST(Ruvia, http2_output_observer_can_submit_new_data_without_losing_it) {
    auto client = ruvia::http2_connection::client({});
    const auto request = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/batch", .content_ = ruvia::http_request_content_plan::streaming()});
    EXPECT_TRUE(request.has_value());
    if (!request.has_value()) {
        return;
    }
    const auto id = *request;
    (void)ruvia::test::drain_output(client);
    EXPECT_TRUE(client.submit_data(id, "first", ruvia::http_stream_end::keep_open, 65535).status_ == ruvia::http_data_submit_status::complete);
    struct observation final {
        ruvia::http2_connection* client_;
        std::optional<ruvia::http_data_submit_result> submitted_{};
        bool failed_{};
    } observed{&client};
    std::string first;
    const auto batch = client.drain_output_batch(16384, first, [](void* context, ruvia::http_stream_id stream, std::size_t) noexcept {
        auto& state = *static_cast<observation*>(context);
        try {
            state.submitted_ = state.client_->submit_data(stream, "second", ruvia::http_stream_end::end_stream, 65535);
        } catch (...) {
            state.failed_ = true;
        }
    }, &observed);
    EXPECT_TRUE(batch.status_ == ruvia::http2_output_batch_status::drained);
    EXPECT_TRUE(!observed.failed_);
    EXPECT_TRUE(observed.submitted_ && observed.submitted_->status_ == ruvia::http_data_submit_status::complete);
    EXPECT_TRUE(observed.submitted_ && observed.submitted_->consumed_bytes_ == 6);
    EXPECT_TRUE(client.wants_write());
    std::string second;
    ruvia::test::drain_output(client, second);
    const auto frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(second));
    EXPECT_TRUE(frame && frame->stream_id_ == id && frame->length_ == 6);
    if (frame) {
        EXPECT_TRUE(std::string_view(second).substr(ruvia::http2_frame_header_bytes) == "second");
    }
}

TEST(Ruvia, http2_output_observer_can_recursively_drain_and_append_frames) {
    auto client = ruvia::http2_connection::client({});
    const auto request = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/batch", .content_ = ruvia::http_request_content_plan::streaming()});
    EXPECT_TRUE(request.has_value());
    if (!request.has_value()) {
        return;
    }
    const auto id = *request;
    (void)ruvia::test::drain_output(client);
    for (const auto payload : {"a", "b", "c", "d"}) {
        EXPECT_TRUE(client.submit_data(id, payload, ruvia::http_stream_end::keep_open, 65535).status_ == ruvia::http_data_submit_status::complete);
    }
    struct observation final {
        ruvia::http2_connection* client_;
        std::string* nested_;
        std::size_t calls_{};
        bool failed_{};
        static void on_data(void* context, ruvia::http_stream_id stream, std::size_t bytes) noexcept {
            auto& state = *static_cast<observation*>(context);
            ++state.calls_;
            if (bytes != 1) {
                state.failed_ = true;
            }
            if (state.calls_ != 1) {
                return;
            }
            try {
                const auto batch = state.client_->drain_output_batch(16384, *state.nested_, &on_data, context);
                state.failed_ |= batch.status_ != ruvia::http2_output_batch_status::drained;
                for (int i = 0; i < 40; ++i) {
                    state.failed_ |= state.client_->submit_data(stream, "x", ruvia::http_stream_end::keep_open, 65535).status_ != ruvia::http_data_submit_status::complete;
                }
                state.failed_ |= state.client_->submit_data(stream, "z", ruvia::http_stream_end::end_stream, 65535).status_ != ruvia::http_data_submit_status::complete;
            } catch (...) {
                state.failed_ = true;
            }
        }
    };
    std::string nested;
    observation observed{&client, &nested};
    std::string first;
    const auto batch = client.drain_output_batch(20, first, &observation::on_data, &observed);
    EXPECT_TRUE(batch.status_ == ruvia::http2_output_batch_status::drained);
    EXPECT_TRUE(!observed.failed_);
    EXPECT_EQ(observed.calls_, std::size_t{4});
    EXPECT_EQ(first.size(), std::size_t{20});
    EXPECT_EQ(nested.size(), std::size_t{20});
    std::string remaining;
    ruvia::test::drain_output(client, remaining);
    std::string payload;
    std::size_t offset = 0;
    while (offset < remaining.size()) {
        const auto frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(std::string_view(remaining).substr(offset)));
        if (!frame || frame->stream_id_ != id || frame->length_ != 1 || remaining.size() - offset < ruvia::http2_frame_header_bytes + frame->length_) {
            break;
        }
        payload.push_back(remaining[offset + ruvia::http2_frame_header_bytes]);
        offset += ruvia::http2_frame_header_bytes + frame->length_;
    }
    EXPECT_EQ(offset, remaining.size());
    EXPECT_TRUE(payload == std::string(40, 'x') + "z");
}

TEST(Ruvia, http2_public_full_output_batch_transfers_storage_and_accounts_data) {
    {
        auto client = ruvia::http2_connection::client({});
        const auto request = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/batch", .content_ = ruvia::http_request_content_plan::streaming()});
        EXPECT_TRUE(request.has_value());
        if (!request.has_value()) {
            return;
        }
        const auto id = *request;
        (void)ruvia::test::drain_output(client);
        const std::string body(8192, 'b');
        EXPECT_TRUE(client.submit_data(id, body, ruvia::http_stream_end::keep_open, 65535).status_ == ruvia::http_data_submit_status::complete);
        std::string output;
        data_output_observations observed;
        ruvia::http2_output_batch_result batch;
        bool threw = false;
        try {
            batch = client.drain_output_batch(16384, output, &data_output_observations::observe, &observed);
        } catch (const std::bad_alloc&) {
            threw = true;
        }
        EXPECT_TRUE(!threw);
        if (threw) {
            return;
        }
        EXPECT_TRUE(batch.status_ == ruvia::http2_output_batch_status::drained);
        EXPECT_EQ(batch.bytes_, body.size() + ruvia::http2_frame_header_bytes);
        const auto frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(output));
        EXPECT_TRUE(frame && frame->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data) && frame->stream_id_ == id && frame->length_ == body.size() && frame->flags_ == 0);
        if (frame) {
            EXPECT_TRUE(std::string_view(output).substr(ruvia::http2_frame_header_bytes) == body);
        }
        EXPECT_TRUE(!client.wants_write());
        EXPECT_EQ(client.pending_data_output_bytes(id), std::size_t{0});
        EXPECT_EQ(observed.count_, std::size_t{1});
        EXPECT_TRUE(observed.entries_[0].stream_id_ == id && observed.entries_[0].payload_bytes_ == body.size());

        output.clear();
        EXPECT_TRUE(client.submit_data(id, {}, ruvia::http_stream_end::end_stream, 65535).status_ == ruvia::http_data_submit_status::complete);
        batch = client.drain_output_batch(0, output, &data_output_observations::observe, &observed);
        EXPECT_TRUE(batch.status_ == ruvia::http2_output_batch_status::drained);
        EXPECT_EQ(batch.bytes_, ruvia::http2_frame_header_bytes);
        const auto empty_end = ruvia::parse_http2_frame_header(ruvia::as_bytes(output));
        EXPECT_TRUE(empty_end && empty_end->stream_id_ == id && empty_end->length_ == 0 && empty_end->flags_ == 1);
        EXPECT_EQ(observed.count_, std::size_t{2});
        EXPECT_TRUE(observed.entries_[1].stream_id_ == id && observed.entries_[1].payload_bytes_ == 0);

        const auto next = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/next", .content_ = ruvia::http_request_content_plan::streaming()});
        EXPECT_TRUE(next.has_value());
        if (!next.has_value()) {
            return;
        }
        const auto next_id = *next;
        (void)ruvia::test::drain_output(client);
        EXPECT_TRUE(client.submit_data(next_id, "tail", ruvia::http_stream_end::end_stream, 65535).status_ == ruvia::http_data_submit_status::complete);
        batch = client.drain_output_batch(16384, output, &data_output_observations::observe, &observed);
        EXPECT_TRUE(batch.status_ == ruvia::http2_output_batch_status::drained);
        EXPECT_EQ(batch.bytes_, ruvia::http2_frame_header_bytes + 4);
        EXPECT_EQ(output.size(), 2 * ruvia::http2_frame_header_bytes + 4);
        if (output.size() >= ruvia::http2_frame_header_bytes) {
            const auto tail = ruvia::parse_http2_frame_header(ruvia::as_bytes(std::string_view(output).substr(ruvia::http2_frame_header_bytes)));
            EXPECT_TRUE(tail && tail->stream_id_ == next_id && tail->length_ == 4 && tail->flags_ == 1);
            if (tail) {
                EXPECT_TRUE(std::string_view(output).substr(2 * ruvia::http2_frame_header_bytes) == "tail");
            }
        }
        EXPECT_EQ(observed.count_, std::size_t{3});
        EXPECT_TRUE(observed.entries_[2].stream_id_ == next_id && observed.entries_[2].payload_bytes_ == 4);
        EXPECT_TRUE(!observed.overflow_);
        EXPECT_TRUE(client.drain_output_batch(16384, output, &data_output_observations::observe, &observed).status_ == ruvia::http2_output_batch_status::empty);
        EXPECT_EQ(observed.count_, std::size_t{3});
    }
}

TEST(Ruvia, http2_public_output_tail_preserves_storage_transfer_and_data_observations) {
    {
        auto client = client_without_preface();
        const std::string padding(4096, 'p');
        const std::array fields{ruvia::http_header_view{"x-padding", padding}};
        std::array<ruvia::http_stream_id, 2> ids{};
        for (std::size_t index = 0; index < 64; ++index) {
            const auto request = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .headers_ = fields, .content_ = ruvia::http_request_content_plan::streaming()});
            EXPECT_TRUE(request.has_value());
            if (!request.has_value()) {
                return;
            }
            if (index < ids.size()) {
                ids[index] = *request;
            }
        }
        const std::array<std::string_view, 2> bodies{"left", "right"};
        for (std::size_t index = 0; index < ids.size(); ++index) {
            EXPECT_TRUE(client.submit_data(ids[index], bodies[index], ruvia::http_stream_end::keep_open, 65535).status_ == ruvia::http_data_submit_status::complete);
        }
        std::string prefix;
        data_output_observations observed;
        const auto first = client.drain_output_batch(160 * 1024, prefix, &data_output_observations::observe, &observed);
        EXPECT_TRUE(first.status_ == ruvia::http2_output_batch_status::drained);
        EXPECT_TRUE(client.wants_write());
        EXPECT_EQ(observed.count_, std::size_t{0});

        std::string tail;
        bool threw = false;
        try {
            const auto last = client.drain_output_batch((std::numeric_limits<std::size_t>::max)(), tail, &data_output_observations::observe, &observed);
            EXPECT_TRUE(last.status_ == ruvia::http2_output_batch_status::drained);
            EXPECT_EQ(last.bytes_, tail.size());
        } catch (const std::bad_alloc&) {
            threw = true;
        }
        EXPECT_TRUE(!threw);
        EXPECT_TRUE(!client.wants_write());
        EXPECT_EQ(observed.count_, ids.size());
        for (std::size_t index = 0; index < ids.size(); ++index) {
            EXPECT_EQ(client.pending_data_output_bytes(ids[index]), std::size_t{0});
            EXPECT_TRUE(observed.entries_[index].stream_id_ == ids[index] && observed.entries_[index].payload_bytes_ == bodies[index].size());
        }
        std::string_view pending(tail);
        std::size_t data_index = 0;
        while (!pending.empty()) {
            const auto frame = next_frame(pending);
            EXPECT_TRUE(frame.has_value());
            if (!frame) {
                break;
            }
            const auto payload = frame->payload_;
            if (frame->is(ruvia::http2_frame_type::data)) {
                EXPECT_TRUE(data_index < ids.size());
                if (data_index < ids.size()) {
                    EXPECT_EQ(frame->header_.stream_id_, ids[data_index]);
                    EXPECT_EQ(payload, bodies[data_index]);
                }
                ++data_index;
            }
        }
        EXPECT_EQ(data_index, ids.size());
    }
}

TEST(Ruvia, http2_public_output_batch_copy_failure_preserves_frame_boundaries) {
    auto client = ruvia::http2_connection::client({});
    std::array<ruvia::http_stream_id, 3> ids{};
    const std::array<std::string, 3> bodies{std::string(32, 'a'), std::string(16, 'b'), std::string(8, 'c')};
    for (auto& id : ids) {
        const auto request = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/batch", .content_ = ruvia::http_request_content_plan::streaming()});
        EXPECT_TRUE(request.has_value());
        if (!request.has_value()) {
            return;
        }
        id = *request;
    }
    (void)ruvia::test::drain_output(client);
    for (std::size_t index = 0; index < ids.size(); ++index) {
        EXPECT_TRUE(client.submit_data(ids[index], bodies[index], ruvia::http_stream_end::keep_open, 65535).status_ == ruvia::http_data_submit_status::complete);
    }
    data_output_observations observed;
    std::string copied = "prefix";
    const auto first_bytes = ruvia::http2_frame_header_bytes + bodies[0].size();
    auto batch = client.drain_output_batch(first_bytes, copied, &data_output_observations::observe, &observed);
    EXPECT_TRUE(batch.status_ == ruvia::http2_output_batch_status::drained);
    EXPECT_EQ(batch.bytes_, first_bytes);
    EXPECT_TRUE(std::string_view(copied).starts_with("prefix"));
    if (copied.size() >= 6) {
        const auto first = ruvia::parse_http2_frame_header(ruvia::as_bytes(std::string_view(copied).substr(6)));
        EXPECT_TRUE(first && first->stream_id_ == ids[0] && first->length_ == bodies[0].size());
        if (first) {
            EXPECT_TRUE(std::string_view(copied).substr(6 + ruvia::http2_frame_header_bytes) == bodies[0]);
        }
    }
    EXPECT_EQ(client.pending_data_output_bytes(ids[0]), std::size_t{0});
    EXPECT_EQ(client.pending_data_output_bytes(ids[1]), bodies[1].size());
    EXPECT_EQ(observed.count_, std::size_t{1});
    EXPECT_TRUE(observed.entries_[0].stream_id_ == ids[0] && observed.entries_[0].payload_bytes_ == bodies[0].size());

    // A unit budget still moves exactly one whole frame per batch.
    std::string suffix;
    batch = client.drain_output_batch(1, suffix, &data_output_observations::observe, &observed);
    EXPECT_TRUE(batch.status_ == ruvia::http2_output_batch_status::drained);
    EXPECT_EQ(batch.bytes_, ruvia::http2_frame_header_bytes + bodies[1].size());
    EXPECT_EQ(client.pending_data_output_bytes(ids[1]), std::size_t{0});
    EXPECT_EQ(observed.count_, std::size_t{2});
    suffix.clear();
    batch = client.drain_output_batch(1, suffix, &data_output_observations::observe, &observed);
    EXPECT_TRUE(batch.status_ == ruvia::http2_output_batch_status::drained);
    EXPECT_EQ(batch.bytes_, ruvia::http2_frame_header_bytes + bodies[2].size());
    const auto last = ruvia::parse_http2_frame_header(ruvia::as_bytes(suffix));
    EXPECT_TRUE(last && last->stream_id_ == ids[2] && last->length_ == bodies[2].size());
    if (last) {
        EXPECT_TRUE(std::string_view(suffix).substr(ruvia::http2_frame_header_bytes) == bodies[2]);
    }
    EXPECT_TRUE(!client.wants_write());
    EXPECT_EQ(observed.count_, std::size_t{3});
    EXPECT_TRUE(observed.entries_[1].stream_id_ == ids[1] && observed.entries_[1].payload_bytes_ == bodies[1].size());
    EXPECT_TRUE(observed.entries_[2].stream_id_ == ids[2] && observed.entries_[2].payload_bytes_ == bodies[2].size());
    EXPECT_TRUE(!observed.overflow_);
}

TEST(Ruvia, http2_public_websocket_handshake_validates_required_subprotocols_and_configures_deflate) {
    auto server = server_without_preface();

    auto wire = client_preface();

    std::string block1;
    ruvia::test::hpack_encoder::encode_header(block1, ":method", "CONNECT");
    ruvia::test::hpack_encoder::encode_header(block1, ":protocol", "websocket");
    ruvia::test::hpack_encoder::encode_header(block1, ":scheme", "https");
    ruvia::test::hpack_encoder::encode_header(block1, ":authority", "example.test");
    ruvia::test::hpack_encoder::encode_header(block1, ":path", "/ws");
    ruvia::test::hpack_encoder::encode_header(block1, "sec-websocket-version", "13");
    ruvia::test::hpack_encoder::encode_header(block1, "sec-websocket-protocol", "other, chat.v1");
    ruvia::test::hpack_encoder::encode_header(block1, "sec-websocket-extensions", "permessage-deflate; client_no_context_takeover");
    append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 1, block1);

    std::string block3;
    ruvia::test::hpack_encoder::encode_header(block3, ":method", "CONNECT");
    ruvia::test::hpack_encoder::encode_header(block3, ":protocol", "websocket");
    ruvia::test::hpack_encoder::encode_header(block3, ":scheme", "https");
    ruvia::test::hpack_encoder::encode_header(block3, ":authority", "example.test");
    ruvia::test::hpack_encoder::encode_header(block3, ":path", "/ws");
    ruvia::test::hpack_encoder::encode_header(block3, "sec-websocket-version", "13");
    ruvia::test::hpack_encoder::encode_header(block3, "sec-websocket-extensions", "permessage-deflate");
    append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 3, block3);

    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
    auto event1 = server.next_event();
    auto* head1 = event1 ? event1->request_head() : nullptr;
    EXPECT_TRUE(head1 != nullptr);
    if (head1 == nullptr) {
        return;
    }

    const auto built_req1 = head1->build_request();
    constexpr std::array<std::string_view, 1> unmatched{"chat.v2"};
    const auto rejected = server.validate_websocket_handshake(1, built_req1, {.supported_subprotocols_ = unmatched, .require_subprotocol_ = true});
    EXPECT_FALSE(rejected.has_value());
    if (!rejected) {
        EXPECT_EQ(ruvia::make_http_protocol_error(rejected.error()).status(), ruvia::http_status::bad_request);
    }

    const auto optional_subprotocol = server.validate_websocket_handshake(1, built_req1, {.supported_subprotocols_ = unmatched, .require_subprotocol_ = false});
    EXPECT_TRUE(optional_subprotocol.has_value());

    constexpr std::array<std::string_view, 2> supported{"chat.v2", "chat.v1"};
    const auto accepted1 = server.validate_websocket_handshake(1, built_req1, {.supported_subprotocols_ = supported, .require_subprotocol_ = true});
    EXPECT_TRUE(accepted1.has_value());

    const auto submitted1 = server.submit_websocket_handshake(1, built_req1, accepted1,
        {
            .supported_subprotocols_ = supported,
            .deflate_ = {.enabled_ = true, .context_takeover_ = true},
        });
    EXPECT_TRUE(submitted1.has_value());
    if (submitted1) {
        EXPECT_EQ(submitted1->subprotocol(), std::string_view("chat.v1"));
        EXPECT_TRUE(submitted1->compression().enabled_);
        EXPECT_TRUE(!submitted1->compression().server_no_context_takeover_);
        EXPECT_TRUE(submitted1->compression().client_no_context_takeover_);
    }

    auto event3 = server.next_event();
    auto* head3 = event3 ? event3->request_head() : nullptr;
    EXPECT_TRUE(head3 != nullptr);
    if (head3 == nullptr) {
        return;
    }

    const auto built_req3 = head3->build_request();
    const auto rejected3 = server.validate_websocket_handshake(3, built_req3, {.supported_subprotocols_ = supported, .require_subprotocol_ = true});
    EXPECT_FALSE(rejected3.has_value());

    const auto accepted3 = server.validate_websocket_handshake(3, built_req3);
    EXPECT_TRUE(accepted3.has_value());
    const auto submitted3 = server.submit_websocket_handshake(3, built_req3, accepted3,
        {
            .deflate_ = {.enabled_ = false},
        });
    EXPECT_TRUE(submitted3.has_value());
    if (submitted3) {
        EXPECT_TRUE(submitted3->subprotocol().empty());
        EXPECT_TRUE(!submitted3->compression().enabled_);
    }
}

TEST(Ruvia, http2_public_websocket_handshake_ignores_rfc6455_key_exchange_fields) {
    // RFC 8441 section 5: :protocol supersedes Sec-WebSocket-Key/-Accept, which
    // a recipient does not process; it neither validates nor rejects them.
    auto server = server_without_preface();

    auto wire = client_preface();
    constexpr std::array<std::pair<std::string_view, std::string_view>, 3> extra{{
        {"sec-websocket-key", "dGhlIHNhbXBsZSBub25jZQ=="},
        {"sec-websocket-accept", "s3pPLMBiTxaQ9kYGzzhZRbK+xOo="},
        {"sec-websocket-protocol", "chat, chat"},
    }};
    std::uint32_t stream_id = 1;
    for (const auto& [name, value] : extra) {
        std::string block;
        ruvia::test::hpack_encoder::encode_header(block, ":method", "CONNECT");
        ruvia::test::hpack_encoder::encode_header(block, ":protocol", "websocket");
        ruvia::test::hpack_encoder::encode_header(block, ":scheme", "https");
        ruvia::test::hpack_encoder::encode_header(block, ":authority", "example.test");
        ruvia::test::hpack_encoder::encode_header(block, ":path", "/ws");
        ruvia::test::hpack_encoder::encode_header(block, "sec-websocket-version", "13");
        ruvia::test::hpack_encoder::encode_header(block, name, value);
        append_frame(wire, ruvia::http2_frame_type::headers, 0x4, stream_id, block);
        stream_id += 2;
    }
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);

    constexpr std::array<std::string_view, 1> supported{"chat"};
    for (std::size_t i = 0; i < extra.size(); ++i) {
        auto event = server.next_event();
        auto* head = event ? event->request_head() : nullptr;
        EXPECT_TRUE(head != nullptr);
        if (head == nullptr) {
            return;
        }
        const auto id = head->stream_id();
        const auto request = head->build_request();
        const auto validation = server.validate_websocket_handshake(id, request, {.supported_subprotocols_ = supported, .require_subprotocol_ = i == 2});
        EXPECT_TRUE(validation.has_value());
        const auto submitted = server.submit_websocket_handshake(id, request, validation, {.supported_subprotocols_ = supported});
        EXPECT_TRUE(submitted.has_value());
        if (submitted) {
            EXPECT_EQ(submitted->subprotocol(), std::string_view(i == 2 ? "chat" : ""));
        }
    }
}

TEST(Ruvia, http2_public_outbound_request_headers_and_trailers_lowercase_standard_tokens) {
    auto client = ruvia::http2_connection::client({.enable_push_ = true});
    auto server = ruvia::http2_connection::server({});
    ruvia::test::output_relay relay;
    auto exchange_value = [&](auto& from, auto& to) {
        EXPECT_TRUE(relay.feed(from, to) == ruvia::http2_feed_status::accepted);
    };
    exchange_value(client, server);
    exchange_value(server, client);

    const std::string long_mixed_name = "X-Mixed-" + std::string(80, 'N');
    const std::string long_lower_name = "x-mixed-" + std::string(80, 'n');
    const std::string last_upper_name = std::string(62, 'a') + "Z";
    const std::string first_upper_name = "Z" + std::string(63, 'b');
    const std::string middle_upper_name = std::string(32, 'c') + "Z" + std::string(32, 'c');
    const std::string last_lower_name = std::string(62, 'a') + "z";
    const std::string first_lower_name = "z" + std::string(63, 'b');
    const std::string middle_lower_name = std::string(32, 'c') + "z" + std::string(32, 'c');
    const std::array headers{ruvia::http_header_view{long_mixed_name, "head-value"}, ruvia::http_header_view{"X-Custom-Head", "short"}, ruvia::http_header_view{last_upper_name, "last-upper"}, ruvia::http_header_view{first_upper_name, "first-upper"}, ruvia::http_header_view{middle_upper_name, "middle-upper"}};
    const std::array normalized{ruvia::http_header_view{long_lower_name, "head-value"}, ruvia::http_header_view{"x-custom-head", "short"}, ruvia::http_header_view{last_lower_name, "last-upper"}, ruvia::http_header_view{first_lower_name, "first-upper"}, ruvia::http_header_view{middle_lower_name, "middle-upper"}};
    const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/mixed", .headers_ = headers, .content_ = ruvia::http_request_content_plan::streaming()});
    EXPECT_TRUE(submitted.has_value());
    const std::array<ruvia::http_header_view, 2> trailers{{{"X-Mixed-Trailer", "tail-value"}, {"X-Second-Trailer", "tail-two"}}};
    EXPECT_TRUE(client.finish_request(1, trailers) == ruvia::http_finish_status::accepted);
    exchange_value(client, server);

    std::optional<ruvia::http_stream_request_head_event> parent;
    while (auto event = server.next_event()) {
        if (auto* head = event->request_head()) {
            const auto built = head->build_request();
            for (const auto& field : normalized) {
                EXPECT_EQ(built.header(field.name()).value_or(""), field.value());
            }
            parent.emplace(std::move(*head));
        } else if (const auto* end = event->message_end()) {
            EXPECT_EQ(end->trailers().size(), std::size_t{2});
            if (end->trailers().size() == 2) {
                EXPECT_EQ(end->trailers()[0].name(), "x-mixed-trailer");
                EXPECT_EQ(end->trailers()[0].value(), "tail-value");
                EXPECT_EQ(end->trailers()[1].name(), "x-second-trailer");
                EXPECT_EQ(end->trailers()[1].value(), "tail-two");
            }
        }
    }
    EXPECT_TRUE(parent.has_value());
    auto pushed = server.submit_push_request(1, {.authority_ = "example.test", .target_ = "/pushed", .headers_ = headers});
    EXPECT_TRUE(pushed.has_value());
    if (pushed) {
        const auto built_push = pushed->build_request();
        for (const auto& field : normalized) {
            EXPECT_EQ(built_push.header(field.name()).value_or(""), field.value());
        }
        EXPECT_TRUE(server.submit_reset(pushed->stream_id(), ruvia::http2_error_code::cancel) == ruvia::http_submit_status::accepted);
    }
    exchange_value(server, client);
    auto promise = client.next_event();
    EXPECT_TRUE(promise && promise->push_promise());
    if (promise && promise->push_promise()) {
        const auto& fields = promise->push_promise()->request_.headers_;
        EXPECT_EQ(fields.size(), normalized.size());
        if (fields.size() == normalized.size()) {
            for (std::size_t i = 0; i < fields.size(); ++i) {
                EXPECT_EQ(fields[i].name(), normalized[i].name());
                EXPECT_EQ(fields[i].value(), normalized[i].value());
            }
        }
    }
    // Consume the abandoned push's terminal event before the next input batch.
    while (client.next_event()) {
    }
    if (parent) {
        ruvia::http_response response;
        response.status(ruvia::http_status::no_content);
        for (const auto& field : headers) {
            response.header(field.name(), field.value());
        }
        const auto result = server.submit_response_head(parent->stream_id(), response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::post, response));
        EXPECT_TRUE(result.has_value());
        exchange_value(server, client);
        bool received_response = false;
        while (auto event = client.next_event()) {
            if (const auto* head = event->response_head()) {
                EXPECT_TRUE(head->head().status() == ruvia::http_status::no_content);
                for (const auto& field : normalized) {
                    EXPECT_EQ(head->head().header(field.name()).value_or(""), field.value());
                }
                received_response = true;
            }
        }
        EXPECT_TRUE(received_response);
    }
}

TEST(Ruvia, http2_public_rejected_connect_releases_capacity_only_after_deferred_fin) {
    auto client = ruvia::http2_connection::client();
    auto wire = settings_frame(setting_payload(ruvia::http2_setting_id::initial_window_size, 0));
    ASSERT_EQ(client.feed(wire), ruvia::http2_feed_status::accepted);
    const auto request = client.submit_request_head(ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "example.test:443"});
    ASSERT_TRUE(request);
    (void)ruvia::test::drain_output(client);

    wire.clear();
    std::string block;
    ruvia::test::hpack_encoder::encode_header(block, ":status", "403");
    append_frame(wire, ruvia::http2_frame_type::headers, 0x5, *request, block);
    ASSERT_EQ(client.feed(wire), ruvia::http2_feed_status::accepted);
    const auto head = client.next_event();
    ASSERT_TRUE(head && head->response_head());
    const auto end = client.next_event();
    ASSERT_TRUE(end && end->message_end());
    EXPECT_FALSE(client.wants_write());
    EXPECT_EQ(client.available_request_streams(1), 0u);

    wire.clear();
    append_frame(wire, ruvia::http2_frame_type::window_update, 0, *request, std::string_view("\0\0\0\1", 4));
    ASSERT_EQ(client.feed(wire), ruvia::http2_feed_status::accepted);
    const auto output = ruvia::test::drain_output(client);
    ASSERT_EQ(output.size(), ruvia::http2_frame_header_bytes);
    const auto frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(output));
    ASSERT_TRUE(frame);
    EXPECT_EQ(frame->type_, static_cast<std::uint8_t>(ruvia::http2_frame_type::data));
    EXPECT_EQ(frame->stream_id_, *request);
    EXPECT_EQ(frame->length_, 0u);
    EXPECT_EQ(frame->flags_, 1);
    EXPECT_EQ(client.available_request_streams(1), 1u);
}

TEST(Ruvia, http2_public_rejected_connect_with_invalid_terminal_length_resets_without_data_frame) {
    auto client = ruvia::http2_connection::client({});
    const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "example.test:443"});
    EXPECT_TRUE(submitted.has_value());
    if (!submitted.has_value()) {
        return;
    }
    const auto stream_id = *submitted;
    (void)ruvia::test::drain_output(client);

    auto wire = settings_frame();
    std::string block;
    ruvia::test::hpack_encoder::encode_header(block, ":status", "403");
    ruvia::test::hpack_encoder::encode_header(block, "content-length", "5");
    append_frame(wire, ruvia::http2_frame_type::headers, 0x5, stream_id, block);

    EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
    const auto closed = client.next_event();
    EXPECT_TRUE(closed && closed->stream_closed());
    if (closed && closed->stream_closed()) {
        EXPECT_EQ(closed->stream_closed()->stream_id(), stream_id);
        EXPECT_TRUE(closed->stream_closed()->try_http2_error() == ruvia::http2_error_code::protocol_error);
    }

    const auto out = ruvia::test::drain_output(client);
    // Peer SETTINGS generates a 9-byte SETTINGS ACK, followed only by the 13-byte RST_STREAM
    // (no spurious 9-byte DATA(END_STREAM) frame may be emitted before RST_STREAM).
    EXPECT_EQ(out.size(), ruvia::http2_frame_header_bytes + ruvia::http2_frame_header_bytes + 4);
    if (out.size() >= ruvia::http2_frame_header_bytes * 2 + 4) {
        const auto rst = ruvia::parse_http2_frame_header(ruvia::as_bytes(std::string_view(out).substr(ruvia::http2_frame_header_bytes, ruvia::http2_frame_header_bytes)));
        EXPECT_TRUE(rst.has_value());
        if (rst) {
            EXPECT_EQ(rst->type_, static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream));
            EXPECT_EQ(rst->stream_id_, stream_id);
            EXPECT_EQ(rst->length_, std::uint32_t{4});
        }
    }
}

// H2-02: Client receiving RST_STREAM(REFUSED_STREAM) after a 1xx informational
// response treats it as a stream reset rather than an unprocessed request.
TEST(Ruvia, http2_public_client_refused_stream_after_informational_is_not_unprocessed) {
    ruvia::test::output_relay relay;
    auto [client, server] = connected_peers(relay);

    const auto sub = client.submit_request_head(ruvia::http_request_head_view{.authority_ = "example.test"});
    EXPECT_TRUE(sub.has_value());
    const auto sid = sub.value();
    relay.transfer(client, server);
    auto sreq = take_request_head(server);
    EXPECT_TRUE(server.submit_interim_response_head(sid, ruvia::http_interim_response_head(ruvia::http_status::early_hints)) == ruvia::http_submit_status::accepted);
    relay.transfer(server, client);
    bool saw_1xx = false;
    while (auto ev = client.next_event()) {
        if (ev->informational_head()) {
            saw_1xx = true;
        }
    }
    EXPECT_TRUE(saw_1xx);

    std::string rst;
    append_frame(rst, ruvia::http2_frame_type::rst_stream, 0, sid, u32_bytes(static_cast<std::uint32_t>(ruvia::http2_error_code::refused_stream)));
    EXPECT_TRUE(client.feed(rst) == ruvia::http2_feed_status::accepted);
    bool saw_unprocessed = false;
    bool saw_closed = false;
    while (auto ev = client.next_event()) {
        if (ev->request_unprocessed()) {
            saw_unprocessed = true;
        }
        if (const auto* closed = ev->stream_closed()) {
            saw_closed = closed->try_http2_error() == ruvia::http2_error_code::refused_stream;
        }
    }
    EXPECT_TRUE(!saw_unprocessed);
    EXPECT_TRUE(saw_closed);
}

// CONNECT 成功时保留但忽略长度；拒绝响应仍按普通 HTTP 正文分帧处理。
TEST(Ruvia, http2_public_client_connect_response_ignores_success_length_and_validates_rejection) {
    ruvia::test::output_relay relay;
    auto [client, server] = connected_peers(relay);

    const auto sub1 = client.submit_request_head(ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "example.test:443"});
    ASSERT_TRUE(sub1.has_value());
    const auto sid1 = *sub1;
    const auto sub2 = client.submit_request_head(ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "example.test:443"});
    ASSERT_TRUE(sub2.has_value());
    const auto sid2 = *sub2;
    (void)ruvia::test::drain_output(client);

    // Valid Content-Length on 200 CONNECT is retained in response_head.headers()
    std::string rblock1;
    ruvia::test::hpack_encoder::encode_header(rblock1, ":status", "200");
    ruvia::test::hpack_encoder::encode_header(rblock1, "content-length", "5");
    std::string rwire1;
    append_frame(rwire1, ruvia::http2_frame_type::headers, 0x4, sid1, rblock1);
    EXPECT_TRUE(client.feed(rwire1) == ruvia::http2_feed_status::accepted);
    bool has_cl = false;
    while (auto ev = client.next_event()) {
        if (auto* rh = ev->response_head()) {
            for (const auto& h : rh->head().headers()) {
                if (h.name() == "content-length" && h.value() == "5") {
                    has_cl = true;
                }
            }
        }
    }
    EXPECT_TRUE(has_cl);
    EXPECT_TRUE(!client.stream_aborted(sid1));

    // 非 2xx CONNECT 的非法 Content-Length 仍触发 PROTOCOL_ERROR。
    std::string rblock2;
    ruvia::test::hpack_encoder::encode_header(rblock2, ":status", "400");
    ruvia::test::hpack_encoder::encode_header(rblock2, "content-length", "not-a-number");
    std::string rwire2;
    append_frame(rwire2, ruvia::http2_frame_type::headers, 0x4, sid2, rblock2);
    EXPECT_TRUE(client.feed(rwire2) == ruvia::http2_feed_status::accepted);
    while (client.next_event()) {
    }
    EXPECT_TRUE(client.stream_aborted(sid2));
}

TEST(Ruvia, http2_public_asterisk_form_request_never_generates_authority) {
    auto client = client_without_preface();
    const auto rejected = client.submit_request_head(ruvia::http_request_head_view{.method_ = "OPTIONS", .authority_ = "example.test", .target_ = "*"});
    EXPECT_TRUE(!rejected.has_value() && rejected.error() == ruvia::http_submit_status::invalid_message);
    EXPECT_TRUE(!client.wants_write());
    const auto accepted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "OPTIONS", .target_ = "*"});
    EXPECT_TRUE(accepted.has_value());
}

TEST(Ruvia, http2_public_built_request_exposes_extended_protocol) {
    ruvia::test::output_relay relay;
    auto [client, server] = connected_peers(relay);

    const std::array websocket_headers{ruvia::http_header_view{"sec-websocket-version", "13"}};
    for (const std::string_view protocol : {"websocket", "connect-udp"}) {
        const ruvia::http_request_head_view head{.method_ = "CONNECT", .protocol_ = protocol, .authority_ = "example.test", .target_ = "/proxy", .headers_ = protocol == "websocket" ? std::span<const ruvia::http_header_view>(websocket_headers) : std::span<const ruvia::http_header_view>{}};
        const auto submitted = client.submit_request_head(head);
        EXPECT_TRUE(submitted.has_value());
        if (!submitted.has_value()) {
            return;
        }
        relay.transfer(client, server);
        auto request_head_event = take_request_head(server);
        EXPECT_TRUE(request_head_event.has_value());
        if (!request_head_event) {
            return;
        }
        const auto request = request_head_event->build_request();
        EXPECT_EQ(request.protocol(), protocol);
        // RFC 8441/9298: :protocol selects the tunnel protocol, so a WebSocket
        // CONNECT must not validate as CONNECT-UDP.
        EXPECT_EQ(ruvia::validate_http_connect_udp_request(request).has_value(), protocol != "websocket");
    }
}

TEST(Ruvia, http2_public_late_responses_after_many_client_cancellations_keep_connection) {
    auto client = ruvia::http2_connection::client({});
    auto settings = settings_frame();
    EXPECT_TRUE(client.feed(settings) == ruvia::http2_feed_status::accepted);
    (void)ruvia::test::drain_output(client);

    ruvia::http_stream_id first_canceled_stream = 0;
    for (std::size_t index = 0; index != 2100; ++index) {
        const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/canceled"});
        EXPECT_TRUE(submitted.has_value());
        if (!submitted.has_value()) {
            return;
        }
        const auto stream_id = *submitted;
        if (index == 0) {
            first_canceled_stream = stream_id;
        }
        EXPECT_TRUE(client.submit_reset(stream_id, ruvia::http2_error_code::cancel) == ruvia::http_submit_status::accepted);
        (void)ruvia::test::drain_output(client);
    }

    const auto active = client.submit_request_head(ruvia::http_request_head_view{.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/active"});
    EXPECT_TRUE(active.has_value());
    if (!active.has_value()) {
        return;
    }
    const auto active_stream = *active;
    (void)ruvia::test::drain_output(client);

    std::string response_block;
    ruvia::test::hpack_encoder::encode_header(response_block, ":status", "200");
    std::string late_head;
    append_frame(late_head, ruvia::http2_frame_type::headers, 0x4, first_canceled_stream, response_block);
    const auto late_head_result = client.feed(late_head);
    EXPECT_TRUE(late_head_result == ruvia::http2_feed_status::accepted);
    if (late_head_result != ruvia::http2_feed_status::accepted) {
        return;
    }
    EXPECT_TRUE(!client.next_event());

    std::string late_data;
    append_frame(late_data, ruvia::http2_frame_type::data, 0x1, first_canceled_stream, "late");
    EXPECT_TRUE(client.feed(late_data) == ruvia::http2_feed_status::accepted);
    EXPECT_TRUE(!client.next_event());
    EXPECT_TRUE(!client.connection_error());

    std::string active_response;
    append_frame(active_response, ruvia::http2_frame_type::headers, 0x5, active_stream, response_block);
    EXPECT_TRUE(client.feed(active_response) == ruvia::http2_feed_status::accepted);
    const auto head = client.next_event();
    EXPECT_TRUE(head && head->response_head() && head->response_head()->stream_id() == active_stream);
    const auto end = client.next_event();
    EXPECT_TRUE(end && end->message_end() && end->message_end()->stream_id() == active_stream);
    EXPECT_TRUE(!client.connection_error());
}

// A promised stream refused while decoding its PUSH_PROMISE is already reset, so
// submit_reset(PROTOCOL_ERROR) does not emit a duplicate RST_STREAM.
TEST(Ruvia, http2_public_rejected_push_promise_does_not_emit_duplicate_late_rst_stream) {
    ruvia::test::output_relay relay;
    auto [client, push_server] = connected_peers(relay, {.enable_push_ = true});
    const auto sub = client.submit_request_head(ruvia::http_request_head_view{.authority_ = "example.test"});
    EXPECT_TRUE(sub.has_value());
    (void)ruvia::test::drain_output(client);

    // An unsafe method (POST) cannot be pushed (RFC 9113 §8.4).
    auto post_payload = u32_bytes(2);
    append_request_fields(post_payload, "POST", "/upload");
    std::string post_wire;
    append_frame(post_wire, ruvia::http2_frame_type::push_promise, 0x4, 1, post_payload);
    EXPECT_TRUE(client.feed(post_wire) == ruvia::http2_feed_status::accepted);
    EXPECT_EQ(ruvia::test::drain_output(client).size(), ruvia::http2_frame_header_bytes + 4);
    EXPECT_TRUE(client.submit_reset(2, ruvia::http2_error_code::protocol_error) == ruvia::http_submit_status::closed);
    EXPECT_TRUE(ruvia::test::drain_output(client).empty());
}

// RFC 9110 §9.3.6：成功 CONNECT 的长度字段仅保留为元数据，不能阻止进入隧道。
TEST(Ruvia, http2_public_successful_connect_ignores_content_length_semantics) {
    for (const bool extended : {false, true}) {
        for (const std::string_view length : {"42", "not-a-number", "1, 2"}) {
            auto client = client_without_preface();
            const auto settings = settings_frame(setting_payload(ruvia::http2_setting_id::enable_connect_protocol, 1));
            EXPECT_TRUE(client.feed(settings) == ruvia::http2_feed_status::accepted);

            const auto submitted = extended ? client.submit_request_head(ruvia::http_request_head_view{.method_ = "CONNECT", .protocol_ = "example", .authority_ = "example.test", .target_ = "/tunnel"}) : client.submit_request_head(ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "example.test:443"});
            EXPECT_TRUE(submitted.has_value());
            if (!submitted.has_value()) {
                continue;
            }
            const auto stream_id = *submitted;
            (void)ruvia::test::drain_output(client);

            std::string block;
            ruvia::test::hpack_encoder::encode_status(block, ruvia::http_status::ok);
            ruvia::test::hpack_encoder::encode_header(block, "content-length", length);
            std::string wire;
            append_frame(wire, ruvia::http2_frame_type::headers, 0x4, stream_id, block);
            append_frame(wire, ruvia::http2_frame_type::data, 0x1, stream_id, "tunnel bytes");
            EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
            bool received_head = false;
            bool received_data = false;
            bool received_end = false;
            while (auto event = client.next_event()) {
                EXPECT_TRUE(event->stream_closed() == nullptr);
                if (const auto* head = event->response_head()) {
                    received_head = true;
                    const auto headers = head->head().headers();
                    EXPECT_EQ(headers.size(), std::size_t{1});
                    if (!headers.empty()) {
                        EXPECT_EQ(headers.front().name(), std::string_view("content-length"));
                        EXPECT_EQ(headers.front().value(), length);
                    }
                } else if (const auto* data = event->data(); data != nullptr && data->kind() == ruvia::http_stream_data_kind::tunnel) {
                    received_data = true;
                    EXPECT_EQ(data->text(), std::string_view("tunnel bytes"));
                } else if (event->tunnel_end() != nullptr) {
                    received_end = true;
                }
            }
            EXPECT_TRUE(received_head);
            EXPECT_TRUE(received_data);
            EXPECT_TRUE(received_end);
            EXPECT_TRUE(client.submit_reset(stream_id, ruvia::http2_error_code::cancel) == ruvia::http_submit_status::accepted);
        }
    }
}

namespace {

template <typename headers_type>
concept request_head_view_accepts_headers = requires(headers_type&& headers) { ruvia::http_request_head_view{.headers_ = std::forward<headers_type>(headers)}; };

static_assert(request_head_view_accepts_headers<const std::vector<ruvia::http_header_view>&>);
static_assert(!request_head_view_accepts_headers<std::vector<ruvia::http_header_view>>);
static_assert(!request_head_view_accepts_headers<std::array<ruvia::http_header_view, 1>>);

// The kind of a request head is derived from its method and protocol alone.
static_assert(ruvia::http_request_head_view{}.kind() == ruvia::http_request_head_kind::regular);
static_assert(ruvia::http_request_head_view{.method_ = "CONNECT"}.kind() == ruvia::http_request_head_kind::connect);
static_assert(ruvia::http_request_head_view{.method_ = "CONNECT", .protocol_ = "websocket"}.kind() == ruvia::http_request_head_kind::extended_connect);
static_assert(ruvia::http_request_head_view{.protocol_ = "connect-udp"}.kind() == ruvia::http_request_head_kind::protocol_upgrade);
static_assert(!ruvia::http_request_head_view{.method_ = "POST", .protocol_ = "websocket"}.kind().has_value());

}  // namespace
