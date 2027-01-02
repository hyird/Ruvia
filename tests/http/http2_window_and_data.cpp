#if defined(RUVIA_ENABLE_HTTP2)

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
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "support/http2_hpack_fixture.h"

namespace {

using namespace ruvia::test::http2;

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
            ASSERT_EQ(feed_wire(client, settings_frame(setting_payload(ruvia::http2_setting_id::initial_window_size, window))), ruvia::http2_feed_status::accepted);
            const auto id = require_http2(client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(6)}));
            (void)ruvia::test::drain_output(client);
            const auto expected_count = (std::min)({std::size_t{6}, static_cast<std::size_t>(window), allowance});
            ruvia::http_data_submit_result submitted{};
            {
                std::string input = "abcdef";
                submitted = client.submit_data(id, input, ruvia::http_stream_end::end_stream, allowance);
                input.assign(input.size(), 'x');
            }
            EXPECT_EQ(submitted.consumed_bytes_, expected_count);
            EXPECT_EQ(submitted.status_, expected_count == 6 ? ruvia::http_data_submit_status::complete : ruvia::http_data_submit_status::backpressured);
            EXPECT_EQ(client.pending_data_output_bytes(id), expected_count);
            auto frames = take_frames(client);
            std::string expected(std::string_view("abcdef").substr(0, expected_count));
            if (expected_count != 6) {
                ASSERT_EQ(feed_wire(client, window_update_frame(id, 6)), ruvia::http2_feed_status::accepted);
                EXPECT_FALSE(client.wants_write());
                EXPECT_EQ(client.pending_data_output_bytes(id), 0U);
                const std::string replacement(6 - expected_count, 'z');
                const auto retried = client.submit_data(id, replacement, ruvia::http_stream_end::end_stream, replacement.size());
                EXPECT_EQ(retried.status_, ruvia::http_data_submit_status::complete);
                EXPECT_EQ(retried.consumed_bytes_, replacement.size());
                expected.append(replacement);
                for (auto& f : take_frames(client)) {
                    frames.push_back(std::move(f));
                }
            }
            std::string received;
            unsigned terminal = 0;
            for (const auto& f : frames) {
                EXPECT_EQ(f.header_.type_, static_cast<std::uint8_t>(ruvia::http2_frame_type::data));
                received.append(f.payload_);
                if ((f.header_.flags_ & flag_end_stream) != 0) {
                    ++terminal;
                    EXPECT_EQ(received.size(), 6U);
                }
            }
            EXPECT_EQ(received, expected);
            EXPECT_EQ(terminal, 1U);
            EXPECT_EQ(client.pending_data_output_bytes(id), 0U);
        }
    }
}

TEST(Ruvia, http2_public_multi_frame_data_is_owned_before_submit_returns) {
    constexpr std::size_t body_size = 2 * ruvia::http2_default_max_frame_size + 7232;
    auto client = ruvia::http2_connection::client({});
    const auto id = require_http2(client.submit_request_head({.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::known_length(body_size)}));
    (void)ruvia::test::drain_output(client);
    std::string expected(body_size, '\0');
    for (std::size_t i = 0; i < expected.size(); ++i) {
        expected[i] = static_cast<char>('a' + i % 26);
    }
    {
        std::string input = expected;
        const auto submitted = client.submit_data(id, input, ruvia::http_stream_end::end_stream, input.size());
        EXPECT_EQ(submitted.status_, ruvia::http_data_submit_status::complete);
        EXPECT_EQ(submitted.consumed_bytes_, body_size);
        input.assign(input.size(), 'x');
    }
    EXPECT_EQ(client.pending_data_output_bytes(id), body_size);
    std::string output;
    EXPECT_EQ(client.drain_output_batch((std::numeric_limits<std::size_t>::max)(), output).status_, ruvia::http2_output_batch_status::drained);
    std::string received;
    received.reserve(body_size);
    std::string_view remaining(output);
    while (!remaining.empty()) {
        const auto frame = next_frame(remaining);
        ASSERT_TRUE(frame && frame->is(ruvia::http2_frame_type::data) && frame->header_.stream_id_ == id);
        EXPECT_LE(frame->header_.length_, ruvia::http2_default_max_frame_size);
        EXPECT_EQ((frame->header_.flags_ & flag_end_stream) != 0, remaining.empty());
        received.append(frame->payload_);
    }
    EXPECT_EQ(received, expected);
    EXPECT_EQ(client.pending_data_output_bytes(id), 0U);
    EXPECT_FALSE(client.wants_write());
}

TEST(Ruvia, http2_public_empty_end_stream_waits_for_both_send_windows) {
    for (const bool finish : {false, true}) {
        auto client = ruvia::http2_connection::client();
        const auto fill_id = require_http2(client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(65535)}));
        const std::string filling(65535, 'f');
        ASSERT_EQ(client.submit_data(fill_id, filling, ruvia::http_stream_end::end_stream, filling.size()).status_, ruvia::http_data_submit_status::complete);
        ASSERT_EQ(feed_wire(client, settings_frame(setting_payload(ruvia::http2_setting_id::initial_window_size, 0))), ruvia::http2_feed_status::accepted);
        const auto id = require_http2(client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming(0)}));
        (void)ruvia::test::drain_output(client);

        const auto end_stream = [&](bool sent) {
            if (finish) {
                EXPECT_EQ(client.finish_request(id), sent ? ruvia::http_finish_status::accepted : ruvia::http_finish_status::backpressured);
                return;
            }
            const auto r = client.submit_data(id, {}, ruvia::http_stream_end::end_stream, 0);
            EXPECT_EQ(r.consumed_bytes_, 0U);
            EXPECT_EQ(r.status_, sent ? ruvia::http_data_submit_status::complete : ruvia::http_data_submit_status::backpressured);
        };
        for (const ruvia::http_stream_id opened : {ruvia::http_stream_id{0}, id}) {
            const auto win = client.send_window_state(id);
            ASSERT_TRUE(win && (win->connection_window_ == 0 || win->stream_window_ == 0));
            end_stream(false);
            EXPECT_FALSE(client.wants_write());
            ASSERT_EQ(feed_wire(client, window_update_frame(opened, 1)), ruvia::http2_feed_status::accepted);
        }
        end_stream(true);
        const auto frames = take_frames(client);
        ASSERT_EQ(frames.size(), 1U);
        EXPECT_EQ(frames[0].header_.type_, static_cast<std::uint8_t>(ruvia::http2_frame_type::data));
        EXPECT_EQ(frames[0].header_.stream_id_, id);
        EXPECT_EQ(frames[0].header_.length_, 0U);
        EXPECT_EQ(frames[0].header_.flags_, flag_end_stream);
        EXPECT_THROW((void)client.submit_data(id, {}, ruvia::http_stream_end::end_stream, 0), std::logic_error);
        EXPECT_FALSE(client.wants_write());
    }
}

TEST(Ruvia, http2_public_data_validates_terminal_length_before_partial_consumption) {
    for (const std::size_t allowance : {std::size_t{0}, std::size_t{2}, std::size_t{8}}) {
        auto client = ruvia::http2_connection::client();
        const auto request = client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(4)});
        ASSERT_TRUE(request);
        const auto id = *request;
        (void)ruvia::test::drain_output(client);
        const auto before = client.send_window_state(id);
        EXPECT_THROW((void)client.submit_data(id, "abcd", static_cast<ruvia::http_stream_end>(2), allowance), std::invalid_argument);
        EXPECT_THROW((void)client.submit_data(id + 2, "abcd", static_cast<ruvia::http_stream_end>(2), allowance), std::invalid_argument);
        for (const std::string_view invalid : {"abc", "abcde"}) {
            const auto rejected = client.submit_data(id, invalid, ruvia::http_stream_end::end_stream, allowance);
            EXPECT_EQ(rejected.status_, ruvia::http_data_submit_status::invalid_message);
            EXPECT_EQ(rejected.consumed_bytes_, 0U);
            EXPECT_FALSE(client.wants_write());
            EXPECT_EQ(client.pending_data_output_bytes(id), 0U);
            const auto after = client.send_window_state(id);
            ASSERT_TRUE(before && after);
            EXPECT_EQ(before->connection_window_, after->connection_window_);
            EXPECT_EQ(before->stream_window_, after->stream_window_);
        }
        const auto first = client.submit_data(id, "abcd", ruvia::http_stream_end::end_stream, 2);
        EXPECT_EQ(first.status_, ruvia::http_data_submit_status::backpressured);
        EXPECT_EQ(first.consumed_bytes_, 2U);
        auto frames = take_frames(client);
        EXPECT_EQ(client.submit_data(id, {}, ruvia::http_stream_end::end_stream, 0).status_, ruvia::http_data_submit_status::invalid_message);
        EXPECT_EQ(client.submit_data(id, "cde", ruvia::http_stream_end::end_stream, 0).status_, ruvia::http_data_submit_status::invalid_message);
        EXPECT_FALSE(client.wants_write());
        EXPECT_EQ(client.submit_data(id, "cd", ruvia::http_stream_end::end_stream, 1).consumed_bytes_, 1U);
        const auto last = client.submit_data(id, "d", ruvia::http_stream_end::end_stream, 1);
        EXPECT_EQ(last.status_, ruvia::http_data_submit_status::complete);
        EXPECT_EQ(last.consumed_bytes_, 1U);
        for (auto& f : take_frames(client)) {
            frames.push_back(std::move(f));
        }
        constexpr std::array<std::string_view, 3> parts{"ab", "c", "d"};
        ASSERT_EQ(frames.size(), parts.size());
        for (std::size_t i = 0; i < parts.size(); ++i) {
            EXPECT_EQ(frames[i].payload_, parts[i]);
            EXPECT_EQ((frames[i].header_.flags_ & flag_end_stream) != 0, i == 2);
        }
    }

    // Max uint64 Content-Length still enforces exact total.
    auto client = ruvia::http2_connection::client();
    const auto id = require_http2(client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length((std::numeric_limits<std::uint64_t>::max)())}));
    const auto short_offer = client.submit_data(id, "a", ruvia::http_stream_end::end_stream);
    EXPECT_EQ(short_offer.status_, ruvia::http_data_submit_status::invalid_message);
    EXPECT_EQ(short_offer.consumed_bytes_, 0U);
    EXPECT_EQ(client.submit_data(id, "a").consumed_bytes_, 1U);
    EXPECT_EQ(client.finish_request(id), ruvia::http_finish_status::invalid_message);
}

TEST(Ruvia, http2_public_response_data_counts_only_consumed_bytes_toward_content_length) {
    for (const bool buffered : {false, true}) {
        auto server = ruvia::http2_connection::server();
        ASSERT_EQ(feed_and_log(server, server_request_wire({}, "GET")).log_.sequence_, "RE");
        ruvia::http_response response;
        if (buffered) {
            response.body("abcd");
            ASSERT_TRUE(server.submit_response_head(1, response).has_value());
        } else {
            response.header("content-length", "4");
            ASSERT_TRUE(server.submit_streaming_response_head(1, std::move(response)).has_value());
        }
        (void)ruvia::test::drain_output(server);
        for (const std::string_view invalid : {"abc", "abcde"}) {
            EXPECT_EQ(server.submit_data(1, invalid, ruvia::http_stream_end::end_stream, 2).status_, ruvia::http_data_submit_status::invalid_message);
            EXPECT_FALSE(server.wants_write());
            EXPECT_EQ(server.send_window_state(1)->available_, 65535U);
        }
        const auto first = server.submit_data(1, "abcd", ruvia::http_stream_end::end_stream, 2);
        EXPECT_EQ(first.status_, ruvia::http_data_submit_status::backpressured);
        EXPECT_EQ(first.consumed_bytes_, 2U);
        const auto f1 = take_frames(server);
        ASSERT_EQ(f1.size(), 1U);
        EXPECT_EQ(f1[0].payload_, "ab");
        EXPECT_EQ(f1[0].header_.flags_ & flag_end_stream, 0U);
        EXPECT_EQ(server.finish_response(1, ruvia::validate_http_response_trailers(std::span<const ruvia::http_header_view>{})), ruvia::http_finish_status::invalid_message);
        EXPECT_FALSE(server.wants_write());
        const auto last = server.submit_data(1, "cd", ruvia::http_stream_end::end_stream, 2);
        EXPECT_EQ(last.status_, ruvia::http_data_submit_status::complete);
        EXPECT_EQ(last.consumed_bytes_, 2U);
        const auto f2 = take_frames(server);
        ASSERT_EQ(f2.size(), 1U);
        EXPECT_EQ(f2[0].payload_, "cd");
        EXPECT_NE(f2[0].header_.flags_ & flag_end_stream, 0U);
    }
}

TEST(Ruvia, http2_public_expectation_gate_does_not_consume_or_retain_data) {
    for (const bool timeout_release : {false, true}) {
        auto client = ruvia::http2_connection::client();
        const auto id = require_http2(client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(4), .expectation_ = ruvia::http_client_request_expectation::continue_}));
        (void)ruvia::test::drain_output(client);
        {
            const std::string input = "body";
            const auto pending = client.submit_data(id, input, ruvia::http_stream_end::end_stream, input.size());
            EXPECT_EQ(pending.status_, ruvia::http_data_submit_status::expectation_pending);
            EXPECT_EQ(pending.consumed_bytes_, 0U);
        }
        EXPECT_EQ(client.pending_data_output_bytes(id), 0U);
        EXPECT_FALSE(client.wants_write());
        if (timeout_release) {
            EXPECT_EQ(client.release_request_content(id), ruvia::http_request_content_release_status::released);
            EXPECT_EQ(client.release_request_content(id), ruvia::http_request_content_release_status::not_pending);
        } else {
            ASSERT_EQ(feed_and_log(client, settings_frame() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers, id, status_block("100"))).status_, ruvia::http2_feed_status::accepted);
            (void)ruvia::test::drain_output(client);
        }
        const auto retried = client.submit_data(id, "next", ruvia::http_stream_end::end_stream, 4);
        EXPECT_EQ(retried.status_, ruvia::http_data_submit_status::complete);
        EXPECT_EQ(retried.consumed_bytes_, 4U);
        const auto frames = take_frames(client);
        ASSERT_EQ(frames.size(), 1U);
        EXPECT_EQ(frames[0].payload_, "next");
        EXPECT_NE(frames[0].header_.flags_ & flag_end_stream, 0U);
    }
}

TEST(Ruvia, http2_public_final_response_abandons_expected_upload_without_throwing) {
    http2_pair peers;
    const auto id = peers.send_request({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(4), .expectation_ = ruvia::http_client_request_expectation::continue_});
    ASSERT_EQ(drain_log(peers.server_).sequence_, "R");
    EXPECT_EQ(peers.client_.submit_data(id, "body", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::expectation_pending);

    ruvia::http_response reply;
    reply.status(ruvia::http_status::expectation_failed);
    reply.body("rejected");
    ASSERT_EQ(submit_buffered_response(peers.server_, id, reply), ruvia::http_submit_status::accepted);
    peers.to_client();

    const auto rejected = peers.client_.submit_data(id, "body", ruvia::http_stream_end::end_stream);
    EXPECT_EQ(rejected.status_, ruvia::http_data_submit_status::closed);
    EXPECT_EQ(rejected.consumed_bytes_, 0U);
    EXPECT_EQ(peers.client_.finish_request(id), ruvia::http_finish_status::closed);
    EXPECT_EQ(peers.client_.finish_stream(id), ruvia::http_finish_status::closed);
    EXPECT_FALSE(peers.client_.wants_write());
    EXPECT_EQ(peers.client_.available_request_streams(1), 0U);

    ASSERT_EQ(peers.client_.submit_reset(id, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
    EXPECT_EQ(peers.client_.available_request_streams(1), 1U);
    const auto clog = drain_log(peers.client_);
    ASSERT_EQ(clog.sequence_, "HDE");
    EXPECT_EQ(clog.responses_[0].signal_, ruvia::http_client_request_content_signal::exchange_complete);
    EXPECT_EQ(clog.text(id), "rejected");

    peers.to_server();
    const auto slog = drain_log(peers.server_);
    ASSERT_EQ(slog.sequence_, "C");
    EXPECT_EQ(slog.closes_[0].stream_id(), id);
    EXPECT_EQ(slog.closes_[0].error(), ruvia::http2_error_code::cancel);
    EXPECT_EQ(slog.closes_[0].source(), ruvia::http_stream_close_source::peer);
}

TEST(Ruvia, http2_public_reset_and_goaway_discard_no_caller_owned_suffix) {
    for (const bool goaway : {false, true}) {
        auto client = ruvia::http2_connection::client();
        const auto id = require_http2(client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(4)}));
        (void)ruvia::test::drain_output(client);
        const auto submitted = client.submit_data(id, "body", ruvia::http_stream_end::end_stream, 2);
        EXPECT_EQ(submitted.status_, ruvia::http_data_submit_status::backpressured);
        EXPECT_EQ(submitted.consumed_bytes_, 2U);
        (void)ruvia::test::drain_output(client);
        const auto wire = settings_frame() + (goaway ? goaway_frame_wire(0, ruvia::http2_error_code::no_error) : rst_stream_frame(id, ruvia::http2_error_code::cancel));
        const auto fed = feed_and_log(client, wire);
        ASSERT_EQ(fed.status_, ruvia::http2_feed_status::accepted);
        EXPECT_TRUE(goaway ? !fed.log_.unprocessed_.empty() : !fed.log_.closes_.empty());
        EXPECT_TRUE(client.stream_aborted(id));
        (void)ruvia::test::drain_output(client);
        const auto retry = client.submit_data(id, "dy", ruvia::http_stream_end::end_stream, 2);
        EXPECT_EQ(retry.status_, ruvia::http_data_submit_status::closed);
        EXPECT_EQ(retry.consumed_bytes_, 0U);
        EXPECT_EQ(client.pending_data_output_bytes(id), 0U);
        EXPECT_FALSE(client.wants_write());
    }
}

TEST(Ruvia, http2_public_window_clamped_data_preserves_stream_order_and_windows) {
    auto client = ruvia::http2_connection::client({});
    const auto set_window = [&](std::uint32_t size) {
        ASSERT_EQ(feed_wire(client, settings_frame(setting_payload(ruvia::http2_setting_id::initial_window_size, size))), ruvia::http2_feed_status::accepted);
    };
    set_window(0);
    const std::array bodies{std::string(4097, 'a'), std::string(1024, 'b'), std::string(8192, 'd')};
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        const auto id = require_http2(client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(bodies[i].size())}));
        const auto blocked = client.submit_data(id, bodies[i], ruvia::http_stream_end::end_stream, bodies[i].size());
        EXPECT_EQ(blocked.status_, ruvia::http_data_submit_status::backpressured);
        EXPECT_EQ(blocked.consumed_bytes_, 0U);
    }
    (void)ruvia::test::drain_output(client);

    std::vector<std::uint32_t> frame_order;
    std::array<std::string, 3> received;
    std::array<unsigned, 3> terminal{};
    const auto collect = [&] {
        for (const auto& f : take_frames(client)) {
            if (f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data)) {
                const auto index = (f.header_.stream_id_ - 1) / 2;
                ASSERT_LT(index, received.size());
                frame_order.push_back(f.header_.stream_id_);
                received[index].append(f.payload_);
                terminal[index] += (f.header_.flags_ & flag_end_stream) != 0;
            }
        }
    };
    set_window(4096);
    collect();
    EXPECT_TRUE(frame_order.empty());
    std::array<std::size_t, 3> consumed{};
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        const auto r = client.submit_data(static_cast<std::uint32_t>(2 * i + 1), bodies[i], ruvia::http_stream_end::end_stream, 4096);
        consumed[i] = r.consumed_bytes_;
        EXPECT_EQ(r.status_, i == 1 ? ruvia::http_data_submit_status::complete : ruvia::http_data_submit_status::backpressured);
    }
    collect();
    EXPECT_EQ(consumed, (std::array<std::size_t, 3>{4096, 1024, 4096}));
    set_window(8192);
    collect();
    EXPECT_EQ(frame_order, (std::vector<std::uint32_t>{1, 3, 5}));
    for (const std::size_t i : {std::size_t{0}, std::size_t{2}}) {
        const auto suffix = std::string_view(bodies[i]).substr(consumed[i]);
        const auto r = client.submit_data(static_cast<std::uint32_t>(2 * i + 1), suffix, ruvia::http_stream_end::end_stream, suffix.size());
        EXPECT_EQ(r.status_, ruvia::http_data_submit_status::complete);
        consumed[i] += r.consumed_bytes_;
    }
    collect();
    EXPECT_EQ(frame_order, (std::vector<std::uint32_t>{1, 3, 5, 1, 5}));
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        EXPECT_EQ(received[i], bodies[i]);
        EXPECT_EQ(terminal[i], 1U);
        const auto win = client.send_window_state(static_cast<std::uint32_t>(2 * i + 1));
        ASSERT_TRUE(win);
        EXPECT_EQ(win->connection_window_, 52222);
        EXPECT_EQ(win->stream_window_, static_cast<std::int32_t>(8192 - bodies[i].size()));
    }
}

TEST(Ruvia, http2_public_reduced_initial_window_keeps_debt_until_positive) {
    auto client = ruvia::http2_connection::client();
    const auto set_win = [&](std::uint32_t size) {
        return feed_wire(client, settings_frame(setting_payload(ruvia::http2_setting_id::initial_window_size, size)));
    };
    ASSERT_EQ(set_win(8), ruvia::http2_feed_status::accepted);
    const auto first_id = require_http2(client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(8)}));
    const auto second_id = require_http2(client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(2)}));
    ASSERT_EQ(client.submit_data(first_id, "abcdef", ruvia::http_stream_end::keep_open, 6).consumed_bytes_, 6U);
    (void)ruvia::test::drain_output(client);

    // RFC 9113 §6.9.2: reduction leaves stream 1 at -2 while stream 3 has 4 bytes.
    ASSERT_EQ(set_win(4), ruvia::http2_feed_status::accepted);
    const auto ack = take_frames(client);
    ASSERT_EQ(ack.size(), 1U);
    EXPECT_EQ(ack[0].header_.type_, static_cast<std::uint8_t>(ruvia::http2_frame_type::settings));
    EXPECT_EQ(ack[0].header_.flags_, flag_ack);
    const auto parallel_win = client.send_window_state(second_id);
    ASSERT_TRUE(parallel_win);
    EXPECT_EQ(parallel_win->available_, 4U);
    EXPECT_EQ(parallel_win->connection_window_, 65535 - 6);

    ASSERT_EQ(feed_wire(client, window_update_frame(first_id, 2)), ruvia::http2_feed_status::accepted);
    const auto blocked = client.submit_data(first_id, "gh", ruvia::http_stream_end::end_stream, 2);
    EXPECT_EQ(blocked.status_, ruvia::http_data_submit_status::backpressured);
    EXPECT_EQ(blocked.consumed_bytes_, 0U);
    EXPECT_FALSE(client.wants_write());

    ASSERT_EQ(client.submit_data(second_id, "ij", ruvia::http_stream_end::end_stream, 2).consumed_bytes_, 2U);
    ASSERT_EQ(feed_wire(client, window_update_frame(first_id, 2)), ruvia::http2_feed_status::accepted);
    ASSERT_EQ(client.submit_data(first_id, "gh", ruvia::http_stream_end::end_stream, 2).consumed_bytes_, 2U);

    const auto frames = take_frames(client);
    ASSERT_EQ(frames.size(), 2U);
    EXPECT_EQ(frames[0].header_.stream_id_, second_id);
    EXPECT_EQ(frames[0].payload_, "ij");
    EXPECT_EQ(frames[0].header_.flags_, flag_end_stream);
    EXPECT_EQ(frames[1].header_.stream_id_, first_id);
    EXPECT_EQ(frames[1].payload_, "gh");
    EXPECT_EQ(frames[1].header_.flags_, flag_end_stream);
}

TEST(Ruvia, http2_public_returned_credit_restores_stream_and_connection_windows_independently) {
    constexpr std::size_t stream_window = 2 * ruvia::http2_default_max_frame_size;
    http2_pair peers({}, {.settings_ = {.initial_window_size_ = stream_window}});
    const auto first_id = require_http2(peers.client_.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(stream_window + 1)}));
    const auto second_id = require_http2(peers.client_.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(stream_window)}));
    peers.to_server();
    ASSERT_EQ(drain_log(peers.server_).sequence_, "RR");
    peers.to_client();

    std::string first_body(stream_window + 1, 'a');
    first_body.back() = 'x';
    std::string second_body(stream_window, 'b');
    second_body.back() = 'y';
    const auto first_prefix = peers.client_.submit_data(first_id, first_body, ruvia::http_stream_end::end_stream, first_body.size());
    const auto second_prefix = peers.client_.submit_data(second_id, second_body, ruvia::http_stream_end::end_stream, second_body.size());
    ASSERT_EQ(first_prefix.consumed_bytes_, stream_window);
    ASSERT_EQ(second_prefix.consumed_bytes_, stream_window - 1);
    peers.to_server();
    std::optional<ruvia::http_received_data_credit> first_credit, second_credit;
    ASSERT_NO_FATAL_FAILURE(take_upload_data(peers.server_, first_id, std::string_view(first_body).substr(0, stream_window), ruvia::http_stream_end::keep_open, first_credit));
    ASSERT_NO_FATAL_FAILURE(take_upload_data(peers.server_, second_id, std::string_view(second_body).substr(0, stream_window - 1), ruvia::http_stream_end::keep_open, second_credit));
    ASSERT_FALSE(peers.server_.next_event());

    const auto b1 = peers.client_.send_window_state(first_id);
    const auto b2 = peers.client_.send_window_state(second_id);
    ASSERT_TRUE(b1 && b2);
    EXPECT_EQ(b1->connection_window_, 0);
    EXPECT_EQ(b1->stream_window_, 0);
    EXPECT_EQ(b2->stream_window_, 1);
    const auto first_suffix = std::string_view(first_body).substr(stream_window);
    const auto second_suffix = std::string_view(second_body).substr(stream_window - 1);
    EXPECT_EQ(peers.client_.submit_data(first_id, first_suffix, ruvia::http_stream_end::end_stream, 1).consumed_bytes_, 0U);
    EXPECT_EQ(peers.client_.submit_data(second_id, second_suffix, ruvia::http_stream_end::end_stream, 1).consumed_bytes_, 0U);
    EXPECT_FALSE(peers.client_.wants_write());

    // Releasing first credit restores shared capacity without raising second stream window.
    first_credit.reset();
    peers.to_client();
    const auto r1 = peers.client_.send_window_state(first_id);
    const auto r2 = peers.client_.send_window_state(second_id);
    ASSERT_TRUE(r1 && r2);
    EXPECT_GT(r1->stream_window_, 0);
    EXPECT_LE(r1->stream_window_, static_cast<std::int32_t>(stream_window));
    EXPECT_EQ(r2->stream_window_, b2->stream_window_);
    EXPECT_EQ(r2->connection_window_, r1->connection_window_);
    EXPECT_GE(r1->connection_window_, 2);

    ASSERT_EQ(peers.client_.submit_data(second_id, second_suffix, ruvia::http_stream_end::end_stream, 1).status_, ruvia::http_data_submit_status::complete);
    ASSERT_EQ(peers.client_.submit_data(first_id, first_suffix, ruvia::http_stream_end::end_stream, 1).status_, ruvia::http_data_submit_status::complete);
    peers.to_server();
    const auto done = drain_log(peers.server_);
    ASSERT_EQ(done.sequence_, "DEDE");
    EXPECT_EQ(done.text(second_id), second_suffix);
    EXPECT_EQ(done.text(first_id), first_suffix);
}

TEST(Ruvia, http2_public_credit_survives_receiving_fin_and_closing_stream) {
    constexpr std::uint32_t cap = 65535;
    constexpr std::size_t prefix_size = 48 * 1024;
    constexpr std::size_t tail_size = 8 * 1024;
    const std::string first_prefix(prefix_size, 'a');
    const std::string first_tail(tail_size, 'z');
    const std::string second_prefix(cap - prefix_size - tail_size, 'b');
    constexpr std::string_view second_tail = "!";

    for (const bool close_before_prefix_release : {false, true}) {
        SCOPED_TRACE(close_before_prefix_release);
        http2_pair peers({.settings_ = {.initial_window_size_ = cap}}, {.settings_ = {.initial_window_size_ = cap}});
        const auto first_id = require_http2(peers.client_.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(prefix_size + tail_size)}));
        const auto second_id = require_http2(peers.client_.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::known_length(second_prefix.size() + 1)}));
        peers.to_server();
        ASSERT_EQ(drain_log(peers.server_).sequence_, "RR");

        std::optional<ruvia::http_received_data_credit> first_prefix_credit, first_tail_credit, second_credit;
        const auto deliver = [&](ruvia::http_stream_id id, std::string_view bytes, ruvia::http_stream_end end, std::optional<ruvia::http_received_data_credit>& credit) {
            const auto d = peers.client_.submit_data(id, bytes, end, bytes.size());
            ASSERT_EQ(d.status_, ruvia::http_data_submit_status::complete);
            ASSERT_EQ(d.consumed_bytes_, bytes.size());
            peers.to_server();
            ASSERT_NO_FATAL_FAILURE(take_upload_data(peers.server_, id, bytes, end, credit));
            ASSERT_FALSE(peers.server_.next_event());
        };
        ASSERT_NO_FATAL_FAILURE(deliver(first_id, first_prefix, ruvia::http_stream_end::keep_open, first_prefix_credit));
        ASSERT_NO_FATAL_FAILURE(deliver(second_id, second_prefix, ruvia::http_stream_end::keep_open, second_credit));
        ASSERT_NO_FATAL_FAILURE(deliver(first_id, first_tail, ruvia::http_stream_end::end_stream, first_tail_credit));

        const auto close_first = [&] {
            ASSERT_EQ(submit_buffered_response(peers.server_, first_id, ruvia::http_response{}), ruvia::http_submit_status::accepted);
            peers.to_client();
            ASSERT_EQ(drain_log(peers.client_).sequence_, "HE");
            EXPECT_FALSE(peers.client_.send_window_state(first_id));
        };

        peers.to_client();
        const auto blocked = peers.client_.send_window_state(second_id);
        ASSERT_TRUE(blocked);
        EXPECT_EQ(blocked->connection_window_, 0);
        EXPECT_EQ(blocked->stream_window_, static_cast<std::int32_t>(cap - second_prefix.size()));
        EXPECT_EQ(peers.client_.submit_data(second_id, second_tail, ruvia::http_stream_end::end_stream, 1).status_, ruvia::http_data_submit_status::backpressured);

        auto before_release = blocked;
        std::size_t released_bytes = 0;
        if (close_before_prefix_release) {
            first_tail_credit.reset();
            released_bytes = tail_size;
            ASSERT_NO_FATAL_FAILURE(close_first());
            before_release = peers.client_.send_window_state(second_id);
            ASSERT_TRUE(before_release);
            EXPECT_LE(before_release->connection_window_, static_cast<std::int32_t>(released_bytes));
            EXPECT_EQ(before_release->stream_window_, blocked->stream_window_);
        }

        first_prefix_credit.reset();
        released_bytes += prefix_size;
        peers.to_client();
        const auto ready = peers.client_.send_window_state(second_id);
        ASSERT_TRUE(ready);
        EXPECT_GT(ready->connection_window_, before_release->connection_window_);
        EXPECT_LE(ready->connection_window_, static_cast<std::int32_t>(released_bytes));
        EXPECT_EQ(ready->stream_window_, blocked->stream_window_);
        ASSERT_NO_FATAL_FAILURE(deliver(second_id, second_tail, ruvia::http_stream_end::end_stream, second_credit));
        if (!close_before_prefix_release) {
            ASSERT_NO_FATAL_FAILURE(close_first());
            const auto while_tail_held = peers.client_.send_window_state(second_id);
            ASSERT_TRUE(while_tail_held);
            EXPECT_LE(while_tail_held->connection_window_, static_cast<std::int32_t>(released_bytes - 1));
            first_tail_credit.reset();
            released_bytes += tail_size;
        }
        peers.to_client();
        const auto after_tail = peers.client_.send_window_state(second_id);
        ASSERT_TRUE(after_tail);
        EXPECT_GE(after_tail->connection_window_, ready->connection_window_ - 1);
        EXPECT_LE(after_tail->connection_window_, static_cast<std::int32_t>(released_bytes - 1));
        EXPECT_EQ(after_tail->stream_window_, ready->stream_window_ - 1);
        EXPECT_FALSE(peers.client_.connection_error());
        EXPECT_FALSE(peers.server_.connection_error());
    }
}

TEST(Ruvia, http2_public_accepts_empty_end_stream_without_stream_credit) {
    auto server = ruvia::http2_connection::server({.settings_ = {.initial_window_size_ = 0}});
    (void)ruvia::test::drain_output(server);
    auto wire = server_request_wire({}, "POST", {}, false);
    append_frame(wire, ruvia::http2_frame_type::settings, flag_ack, 0);
    const auto first = feed_and_log(server, wire);
    ASSERT_EQ(first.status_, ruvia::http2_feed_status::accepted);
    ASSERT_EQ(first.log_.sequence_, "R");
    EXPECT_TRUE(first.log_.requests_[0].snapshot().body_open_);

    const auto end = feed_and_log(server, make_frame(ruvia::http2_frame_type::data, flag_end_stream, 1));
    ASSERT_EQ(end.status_, ruvia::http2_feed_status::accepted);
    ASSERT_EQ(end.log_.sequence_, "E");
    EXPECT_EQ(end.log_.ends_[0].stream_id_, 1U);
}

TEST(Ruvia, http2_output_observer_can_submit_new_data_without_losing_it) {
    auto client = ruvia::http2_connection::client({});
    const auto id = require_http2(client.submit_request_head({.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/batch", .content_ = ruvia::http_request_content_plan::streaming()}));
    (void)ruvia::test::drain_output(client);
    ASSERT_EQ(client.submit_data(id, "first", ruvia::http_stream_end::keep_open, 65535).status_, ruvia::http_data_submit_status::complete);
    struct observation final {
        ruvia::http2_connection* client_;
        std::optional<ruvia::http_data_submit_result> submitted_{};
        bool failed_{};
    } observed{&client};
    std::string first;
    const auto batch = client.drain_output_batch(16384, first, [](void* ctx, ruvia::http_stream_id stream, std::size_t) noexcept {
        auto& state = *static_cast<observation*>(ctx);
        try {
            state.submitted_ = state.client_->submit_data(stream, "second", ruvia::http_stream_end::end_stream, 65535);
        } catch (...) {
            state.failed_ = true;
        }
    }, &observed);
    EXPECT_EQ(batch.status_, ruvia::http2_output_batch_status::drained);
    EXPECT_FALSE(observed.failed_);
    ASSERT_TRUE(observed.submitted_);
    EXPECT_EQ(observed.submitted_->status_, ruvia::http_data_submit_status::complete);
    EXPECT_EQ(observed.submitted_->consumed_bytes_, 6U);
    EXPECT_TRUE(client.wants_write());
    const auto frames = take_frames(client);
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].header_.stream_id_, id);
    EXPECT_EQ(frames[0].payload_, "second");
}

TEST(Ruvia, http2_output_observer_can_recursively_drain_and_append_frames) {
    auto client = ruvia::http2_connection::client({});
    const auto id = require_http2(client.submit_request_head({.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/batch", .content_ = ruvia::http_request_content_plan::streaming()}));
    (void)ruvia::test::drain_output(client);
    for (const auto p : {"a", "b", "c", "d"}) {
        ASSERT_EQ(client.submit_data(id, p, ruvia::http_stream_end::keep_open, 65535).status_, ruvia::http_data_submit_status::complete);
    }
    struct observation final {
        ruvia::http2_connection* client_;
        std::string* nested_;
        std::size_t calls_{};
        bool failed_{};
        static void on_data(void* ctx, ruvia::http_stream_id stream, std::size_t bytes) noexcept {
            auto& s = *static_cast<observation*>(ctx);
            ++s.calls_;
            s.failed_ |= bytes != 1;
            if (s.calls_ != 1) {
                return;
            }
            try {
                s.failed_ |= s.client_->drain_output_batch(16384, *s.nested_, &on_data, ctx).status_ != ruvia::http2_output_batch_status::drained;
                for (int i = 0; i < 40; ++i) {
                    s.failed_ |= s.client_->submit_data(stream, "x", ruvia::http_stream_end::keep_open, 65535).status_ != ruvia::http_data_submit_status::complete;
                }
                s.failed_ |= s.client_->submit_data(stream, "z", ruvia::http_stream_end::end_stream, 65535).status_ != ruvia::http_data_submit_status::complete;
            } catch (...) {
                s.failed_ = true;
            }
        }
    };
    std::string nested, first;
    observation observed{&client, &nested};
    EXPECT_EQ(client.drain_output_batch(20, first, &observation::on_data, &observed).status_, ruvia::http2_output_batch_status::drained);
    EXPECT_FALSE(observed.failed_);
    EXPECT_EQ(observed.calls_, 4U);
    EXPECT_EQ(first.size(), 20U);
    EXPECT_EQ(nested.size(), 20U);
    std::string payload;
    for (const auto& f : take_frames(client)) {
        EXPECT_EQ(f.header_.stream_id_, id);
        EXPECT_EQ(f.payload_.size(), 1U);
        payload.append(f.payload_);
    }
    EXPECT_EQ(payload, std::string(40, 'x') + "z");
}

TEST(Ruvia, http2_public_full_output_batch_transfers_storage_and_accounts_data) {
    auto client = ruvia::http2_connection::client({});
    const auto id = require_http2(client.submit_request_head({.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/batch", .content_ = ruvia::http_request_content_plan::streaming()}));
    (void)ruvia::test::drain_output(client);
    const std::string body(8192, 'b');
    ASSERT_EQ(client.submit_data(id, body, ruvia::http_stream_end::keep_open, 65535).status_, ruvia::http_data_submit_status::complete);

    std::string output;
    data_output_observations observed;
    auto batch = client.drain_output_batch(16384, output, &data_output_observations::observe, &observed);
    EXPECT_EQ(batch.status_, ruvia::http2_output_batch_status::drained);
    EXPECT_EQ(batch.bytes_, body.size() + ruvia::http2_frame_header_bytes);
    const auto f1 = ruvia::parse_http2_frame_header(ruvia::as_bytes(output));
    ASSERT_TRUE(f1 && f1->stream_id_ == id && f1->length_ == body.size() && f1->flags_ == 0);
    EXPECT_EQ(std::string_view(output).substr(ruvia::http2_frame_header_bytes), body);
    EXPECT_FALSE(client.wants_write());
    EXPECT_EQ(client.pending_data_output_bytes(id), 0U);
    EXPECT_EQ(observed.count_, 1U);
    EXPECT_EQ(observed.entries_[0].payload_bytes_, body.size());

    output.clear();
    ASSERT_EQ(client.submit_data(id, {}, ruvia::http_stream_end::end_stream, 65535).status_, ruvia::http_data_submit_status::complete);
    batch = client.drain_output_batch(0, output, &data_output_observations::observe, &observed);
    EXPECT_EQ(batch.status_, ruvia::http2_output_batch_status::drained);
    EXPECT_EQ(batch.bytes_, ruvia::http2_frame_header_bytes);
    EXPECT_EQ(observed.count_, 2U);
    EXPECT_EQ(observed.entries_[1].payload_bytes_, 0U);

    const auto next_id = require_http2(client.submit_request_head({.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/next", .content_ = ruvia::http_request_content_plan::streaming()}));
    (void)ruvia::test::drain_output(client);
    ASSERT_EQ(client.submit_data(next_id, "tail", ruvia::http_stream_end::end_stream, 65535).status_, ruvia::http_data_submit_status::complete);
    batch = client.drain_output_batch(16384, output, &data_output_observations::observe, &observed);
    EXPECT_EQ(batch.status_, ruvia::http2_output_batch_status::drained);
    EXPECT_EQ(batch.bytes_, ruvia::http2_frame_header_bytes + 4);
    EXPECT_EQ(output.size(), 2 * ruvia::http2_frame_header_bytes + 4);
    EXPECT_EQ(std::string_view(output).substr(2 * ruvia::http2_frame_header_bytes), "tail");
    EXPECT_EQ(observed.count_, 3U);
    EXPECT_EQ(observed.entries_[2].stream_id_, next_id);
    EXPECT_EQ(observed.entries_[2].payload_bytes_, 4U);
    EXPECT_FALSE(observed.overflow_);
    EXPECT_EQ(client.drain_output_batch(16384, output, &data_output_observations::observe, &observed).status_, ruvia::http2_output_batch_status::empty);
}

TEST(Ruvia, http2_public_output_tail_and_unit_budget_preserve_frame_boundaries) {
    // Tail transfer preserves storage and data observations after partial prefix drain.
    {
        auto client = client_without_preface();
        const std::string padding(4096, 'p');
        const std::array fields{ruvia::http_header_view{"x-padding", padding}};
        std::array<ruvia::http_stream_id, 2> ids{};
        for (std::size_t i = 0; i < 64; ++i) {
            const auto id = require_http2(client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .headers_ = fields, .content_ = ruvia::http_request_content_plan::streaming()}));
            if (i < ids.size()) {
                ids[i] = id;
            }
        }
        constexpr std::array<std::string_view, 2> bodies{"left", "right"};
        for (std::size_t i = 0; i < ids.size(); ++i) {
            ASSERT_EQ(client.submit_data(ids[i], bodies[i], ruvia::http_stream_end::keep_open, 65535).status_, ruvia::http_data_submit_status::complete);
        }
        std::string prefix, tail;
        data_output_observations observed;
        EXPECT_EQ(client.drain_output_batch(160 * 1024, prefix, &data_output_observations::observe, &observed).status_, ruvia::http2_output_batch_status::drained);
        EXPECT_TRUE(client.wants_write());
        EXPECT_EQ(observed.count_, 0U);
        const auto last = client.drain_output_batch((std::numeric_limits<std::size_t>::max)(), tail, &data_output_observations::observe, &observed);
        EXPECT_EQ(last.status_, ruvia::http2_output_batch_status::drained);
        EXPECT_EQ(last.bytes_, tail.size());
        EXPECT_FALSE(client.wants_write());
        ASSERT_EQ(observed.count_, 2U);
        std::string_view pending(tail);
        std::size_t data_index = 0;
        while (!pending.empty()) {
            const auto f = next_frame(pending);
            ASSERT_TRUE(f);
            if (f->is(ruvia::http2_frame_type::data)) {
                ASSERT_LT(data_index, ids.size());
                EXPECT_EQ(f->header_.stream_id_, ids[data_index]);
                EXPECT_EQ(f->payload_, bodies[data_index]);
                EXPECT_EQ(observed.entries_[data_index].payload_bytes_, bodies[data_index].size());
                ++data_index;
            }
        }
        EXPECT_EQ(data_index, 2U);
    }
    // Non-empty destination & 1-byte budget still move exactly one whole frame per batch.
    {
        auto client = ruvia::http2_connection::client({});
        const std::array<std::string, 3> bodies{std::string(32, 'a'), std::string(16, 'b'), std::string(8, 'c')};
        std::array<ruvia::http_stream_id, 3> ids{};
        for (auto& id : ids) {
            id = require_http2(client.submit_request_head({.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/batch", .content_ = ruvia::http_request_content_plan::streaming()}));
        }
        (void)ruvia::test::drain_output(client);
        for (std::size_t i = 0; i < ids.size(); ++i) {
            ASSERT_EQ(client.submit_data(ids[i], bodies[i], ruvia::http_stream_end::keep_open, 65535).status_, ruvia::http_data_submit_status::complete);
        }
        data_output_observations observed;
        std::string copied = "prefix";
        const auto first_bytes = ruvia::http2_frame_header_bytes + bodies[0].size();
        EXPECT_EQ(client.drain_output_batch(first_bytes, copied, &data_output_observations::observe, &observed).bytes_, first_bytes);
        EXPECT_TRUE(copied.starts_with("prefix"));
        EXPECT_EQ(std::string_view(copied).substr(6 + ruvia::http2_frame_header_bytes), bodies[0]);
        EXPECT_EQ(client.pending_data_output_bytes(ids[0]), 0U);
        EXPECT_EQ(client.pending_data_output_bytes(ids[1]), bodies[1].size());

        std::string suffix;
        EXPECT_EQ(client.drain_output_batch(1, suffix, &data_output_observations::observe, &observed).bytes_, ruvia::http2_frame_header_bytes + bodies[1].size());
        suffix.clear();
        EXPECT_EQ(client.drain_output_batch(1, suffix, &data_output_observations::observe, &observed).bytes_, ruvia::http2_frame_header_bytes + bodies[2].size());
        EXPECT_EQ(std::string_view(suffix).substr(ruvia::http2_frame_header_bytes), bodies[2]);
        EXPECT_FALSE(client.wants_write());
        EXPECT_EQ(observed.count_, 3U);
        EXPECT_FALSE(observed.overflow_);
    }
}

TEST(Ruvia, http2_public_websocket_handshake_validates_subprotocols_deflate_and_ignores_rfc6455_keys) {
    auto server = server_without_preface();
    auto wire = client_preface();
    append_frame(wire, ruvia::http2_frame_type::headers, flag_end_headers, 1, connect_block("example.test", "websocket", "/ws", {{"sec-websocket-version", "13"}, {"sec-websocket-protocol", "other, chat.v1"}, {"sec-websocket-extensions", "permessage-deflate; client_no_context_takeover"}}));
    append_frame(wire, ruvia::http2_frame_type::headers, flag_end_headers, 3, connect_block("example.test", "websocket", "/ws", {{"sec-websocket-version", "13"}, {"sec-websocket-extensions", "permessage-deflate"}}));
    constexpr std::array<std::pair<std::string_view, std::string_view>, 3> rfc6455_extra{{{"sec-websocket-key", "dGhlIHNhbXBsZSBub25jZQ=="}, {"sec-websocket-accept", "s3pPLMBiTxaQ9kYGzzhZRbK+xOo="}, {"sec-websocket-protocol", "chat, chat"}}};
    for (std::size_t i = 0; i < rfc6455_extra.size(); ++i) {
        append_frame(wire, ruvia::http2_frame_type::headers, flag_end_headers, static_cast<std::uint32_t>(5 + 2 * i), connect_block("example.test", "websocket", "/ws", {{"sec-websocket-version", "13"}, rfc6455_extra[i]}));
    }

    const auto fed = feed_and_log(server, wire);
    ASSERT_EQ(fed.status_, ruvia::http2_feed_status::accepted);
    ASSERT_EQ(fed.log_.requests_.size(), 5U);

    const auto req1 = fed.log_.requests_[0].build_request();
    constexpr std::array<std::string_view, 1> unmatched{"chat.v2"};
    const auto rejected = server.validate_websocket_handshake(1, req1, {.supported_subprotocols_ = unmatched, .require_subprotocol_ = true});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ruvia::make_http_protocol_error(rejected.error()).status(), ruvia::http_status::bad_request);
    EXPECT_TRUE(server.validate_websocket_handshake(1, req1, {.supported_subprotocols_ = unmatched, .require_subprotocol_ = false}).has_value());

    constexpr std::array<std::string_view, 2> supported{"chat.v2", "chat.v1"};
    const auto acc1 = server.validate_websocket_handshake(1, req1, {.supported_subprotocols_ = supported, .require_subprotocol_ = true});
    ASSERT_TRUE(acc1.has_value());
    const auto sub1 = server.submit_websocket_handshake(1, req1, acc1, {.supported_subprotocols_ = supported, .deflate_ = {.enabled_ = true, .context_takeover_ = true}});
    ASSERT_TRUE(sub1.has_value());
    EXPECT_EQ(sub1->subprotocol(), "chat.v1");
    EXPECT_TRUE(sub1->compression().enabled_);
    EXPECT_FALSE(sub1->compression().server_no_context_takeover_);
    EXPECT_TRUE(sub1->compression().client_no_context_takeover_);

    const auto req3 = fed.log_.requests_[1].build_request();
    EXPECT_FALSE(server.validate_websocket_handshake(3, req3, {.supported_subprotocols_ = supported, .require_subprotocol_ = true}).has_value());
    const auto acc3 = server.validate_websocket_handshake(3, req3);
    ASSERT_TRUE(acc3.has_value());
    const auto sub3 = server.submit_websocket_handshake(3, req3, acc3, {.deflate_ = {.enabled_ = false}});
    ASSERT_TRUE(sub3.has_value());
    EXPECT_TRUE(sub3->subprotocol().empty());
    EXPECT_FALSE(sub3->compression().enabled_);

    // RFC 8441 §5: :protocol supersedes Sec-WebSocket-Key/-Accept.
    constexpr std::array<std::string_view, 1> chat{"chat"};
    for (std::size_t i = 0; i < rfc6455_extra.size(); ++i) {
        const auto id = fed.log_.requests_[2 + i].stream_id();
        const auto req = fed.log_.requests_[2 + i].build_request();
        const auto val = server.validate_websocket_handshake(id, req, {.supported_subprotocols_ = chat, .require_subprotocol_ = i == 2});
        ASSERT_TRUE(val.has_value());
        const auto sub = server.submit_websocket_handshake(id, req, val, {.supported_subprotocols_ = chat});
        ASSERT_TRUE(sub.has_value());
        EXPECT_EQ(sub->subprotocol(), i == 2 ? "chat" : "");
    }
}

TEST(Ruvia, http2_public_outbound_request_headers_and_trailers_lowercase_standard_tokens) {
    http2_pair peers({.enable_push_ = true});
    const std::string long_mixed = "X-Mixed-" + std::string(80, 'N'), long_lower = "x-mixed-" + std::string(80, 'n');
    const std::string last_u = std::string(62, 'a') + "Z", last_l = std::string(62, 'a') + "z";
    const std::string first_u = "Z" + std::string(63, 'b'), first_l = "z" + std::string(63, 'b');
    const std::string mid_u = std::string(32, 'c') + "Z" + std::string(32, 'c'), mid_l = std::string(32, 'c') + "z" + std::string(32, 'c');
    const std::array headers{ruvia::http_header_view{long_mixed, "head-value"}, ruvia::http_header_view{"X-Custom-Head", "short"}, ruvia::http_header_view{last_u, "last-upper"}, ruvia::http_header_view{first_u, "first-upper"}, ruvia::http_header_view{mid_u, "middle-upper"}};
    const std::array normalized{ruvia::http_header_view{long_lower, "head-value"}, ruvia::http_header_view{"x-custom-head", "short"}, ruvia::http_header_view{last_l, "last-upper"}, ruvia::http_header_view{first_l, "first-upper"}, ruvia::http_header_view{mid_l, "middle-upper"}};

    const auto id = require_http2(peers.client_.submit_request_head({.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/mixed", .headers_ = headers, .content_ = ruvia::http_request_content_plan::streaming()}));
    const std::array<ruvia::http_header_view, 2> trailers{{{"X-Mixed-Trailer", "tail-value"}, {"X-Second-Trailer", "tail-two"}}};
    ASSERT_EQ(peers.client_.finish_request(id, trailers), ruvia::http_finish_status::accepted);
    peers.to_server();
    const auto slog = drain_log(peers.server_);
    ASSERT_EQ(slog.sequence_, "RE");
    const auto req = slog.requests_[0].build_request();
    for (const auto& f : normalized) {
        EXPECT_EQ(req.header(f.name()), f.value());
    }
    ASSERT_EQ(slog.ends_[0].trailers_.size(), 2U);
    EXPECT_EQ(slog.ends_[0].trailers_[0].name(), "x-mixed-trailer");
    EXPECT_EQ(slog.ends_[0].trailers_[1].name(), "x-second-trailer");

    const auto pushed = peers.server_.submit_push_request(id, {.authority_ = "example.test", .target_ = "/pushed", .headers_ = headers});
    ASSERT_TRUE(pushed.has_value());
    const auto built_push = pushed->build_request();
    for (const auto& f : normalized) {
        EXPECT_EQ(built_push.header(f.name()), f.value());
    }
    ASSERT_EQ(peers.server_.submit_reset(pushed->stream_id(), ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
    peers.to_client();
    const auto plog = drain_log(peers.client_);
    ASSERT_EQ(plog.pushes_.size(), 1U);
    ASSERT_EQ(plog.pushes_[0].request_.headers_.size(), normalized.size());
    for (std::size_t i = 0; i < normalized.size(); ++i) {
        EXPECT_EQ(plog.pushes_[0].request_.headers_[i].name(), normalized[i].name());
        EXPECT_EQ(plog.pushes_[0].request_.headers_[i].value(), normalized[i].value());
    }

    ruvia::http_response response;
    response.status(ruvia::http_status::no_content);
    for (const auto& f : headers) {
        response.header(f.name(), f.value());
    }
    ASSERT_TRUE(peers.server_.submit_response_head(id, response).has_value());
    peers.to_client();
    const auto rlog = drain_log(peers.client_);
    ASSERT_EQ(rlog.responses_.size(), 1U);
    EXPECT_EQ(rlog.responses_[0].head_.status(), ruvia::http_status::no_content);
    for (const auto& f : normalized) {
        EXPECT_EQ(rlog.responses_[0].head_.header(f.name()), f.value());
    }
}

TEST(Ruvia, http2_connect_fin_before_response_keeps_the_client_send_half_closed) {
    for (const bool accept : {false, true}) {
        http2_pair peers;
        const auto id = peers.send_request({.method_ = "CONNECT", .authority_ = "example.test:443"});
        ASSERT_TRUE(take_request_head(peers.server_));
        EXPECT_THROW((void)peers.client_.submit_data(id, "early"), std::logic_error);
        constexpr std::array trailers{ruvia::http_header_view{"x-final", "1"}};
        EXPECT_EQ(peers.client_.finish_request(id, trailers), ruvia::http_finish_status::invalid_message);
        ASSERT_EQ(peers.client_.finish_request(id), ruvia::http_finish_status::accepted);
        peers.to_server();
        EXPECT_FALSE(peers.server_.next_event());
        ruvia::http_response response;
        if (accept) {
            ASSERT_TRUE(peers.server_.submit_connect_response_head(id, response).has_value());
            EXPECT_EQ(drain_log(peers.server_).sequence_, "X");
            peers.to_client();
            EXPECT_EQ(drain_log(peers.client_).sequence_, "H");
            EXPECT_THROW((void)peers.client_.submit_data(id, "late"), std::logic_error);
            ASSERT_EQ(peers.server_.submit_data(id, "reply", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
            peers.to_client();
            const auto reply = drain_log(peers.client_);
            EXPECT_EQ(reply.sequence_, "TX");
            EXPECT_EQ(reply.text(id), "reply");
        } else {
            response.status(ruvia::http_status::forbidden);
            ASSERT_TRUE(peers.server_.submit_response_head(id, response).has_value());
            EXPECT_FALSE(peers.server_.next_event());
            peers.to_client();
            EXPECT_EQ(drain_log(peers.client_).sequence_, "HE");
        }
        EXPECT_FALSE(peers.client_.wants_write());
        EXPECT_EQ(peers.client_.available_request_streams(1), 1U);
    }
}

TEST(Ruvia, http2_public_rejected_connect_deferred_fin_and_invalid_terminal_length) {
    // 1. A SETTINGS reduction may arrive before the rejection or later in
    // the same feed. Neither releases the slot before DATA(END_STREAM).
    for (const bool shrink_after_response : {false, true}) {
        auto client = ruvia::http2_connection::client();
        const auto zero_window = setting_payload(ruvia::http2_setting_id::initial_window_size, 0);
        auto settings = setting_payload(ruvia::http2_setting_id::max_concurrent_streams, 1);
        if (!shrink_after_response) {
            settings += zero_window;
        }
        ASSERT_EQ(feed_wire(client, settings_frame(settings)), ruvia::http2_feed_status::accepted);
        const auto id = require_http2(client.submit_request_head({.method_ = "CONNECT", .authority_ = "example.test:443"}));
        (void)ruvia::test::drain_output(client);
        auto wire = make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, id, status_block("403"));
        if (shrink_after_response) {
            wire += settings_frame(zero_window);
        }
        const auto fed = feed_and_log(client, wire);
        ASSERT_EQ(fed.status_, ruvia::http2_feed_status::accepted);
        ASSERT_EQ(fed.log_.sequence_, "HE");
        EXPECT_EQ(ruvia::test::drain_output(client), shrink_after_response ? make_frame(ruvia::http2_frame_type::settings, flag_ack, 0) : std::string{});
        EXPECT_EQ(client.available_request_streams(1), 0U);
        const auto next = client.submit_request_head({.authority_ = "example.test"});
        ASSERT_FALSE(next);
        EXPECT_EQ(next.error(), ruvia::http_submit_status::peer_stream_limit_reached);
        ASSERT_EQ(feed_wire(client, window_update_frame(id, 1)), ruvia::http2_feed_status::accepted);
        const auto frames = take_frames(client);
        ASSERT_EQ(frames.size(), 1U);
        EXPECT_EQ(frames[0].header_.type_, static_cast<std::uint8_t>(ruvia::http2_frame_type::data));
        EXPECT_EQ(frames[0].header_.stream_id_, id);
        EXPECT_EQ(frames[0].header_.length_, 0U);
        EXPECT_EQ(frames[0].header_.flags_, flag_end_stream);
        EXPECT_EQ(client.available_request_streams(1), 1U);
    }
    // 2. Rejected CONNECT with impossible terminal Content-Length emits only RST_STREAM (no spurious DATA(END_STREAM)).
    {
        auto client = ruvia::http2_connection::client({});
        const auto id = require_http2(client.submit_request_head({.method_ = "CONNECT", .authority_ = "example.test:443"}));
        (void)ruvia::test::drain_output(client);
        const auto wire = settings_frame() + make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, id, status_block("403", {{"content-length", "5"}}));
        const auto fed = feed_and_log(client, wire);
        ASSERT_EQ(fed.log_.sequence_, "C");
        EXPECT_EQ(fed.log_.closes_[0].stream_id(), id);
        EXPECT_EQ(fed.log_.closes_[0].error(), ruvia::http2_error_code::protocol_error);
        const auto frames = take_frames(client);
        ASSERT_EQ(frames.size(), 2U);
        EXPECT_EQ(frames[0].header_.type_, static_cast<std::uint8_t>(ruvia::http2_frame_type::settings));
        EXPECT_EQ(frames[1].header_.type_, static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream));
        EXPECT_EQ(frames[1].header_.stream_id_, id);
    }
}

TEST(Ruvia, http2_server_refusal_requires_an_unprocessed_request) {
    http2_pair peers({.enable_push_ = true});
    constexpr auto refused = ruvia::http2_error_code::refused_stream;
    const auto fresh = peers.send_request();
    ASSERT_TRUE(take_request_head(peers.server_));
    ASSERT_EQ(peers.server_.submit_reset(fresh, refused), ruvia::http_submit_status::accepted);
    peers.to_client();
    EXPECT_EQ(drain_log(peers.client_).unprocessed_, (std::vector<ruvia::http_stream_id>{fresh}));

    const auto interim = peers.send_request();
    ASSERT_TRUE(take_request_head(peers.server_));
    ASSERT_TRUE(peers.server_.submit_interim_response_head(interim, ruvia::http_interim_response_head(ruvia::http_status::early_hints)));
    const auto final = peers.send_request();
    ASSERT_TRUE(take_request_head(peers.server_));
    ASSERT_TRUE(peers.server_.submit_streaming_response_head(final, ruvia::http_response{}));
    const auto parent = peers.send_request();
    ASSERT_TRUE(take_request_head(peers.server_));
    ASSERT_TRUE(peers.server_.submit_push_request(parent, {.authority_ = "example.test", .target_ = "/asset"}));
    peers.to_client();
    const auto started = drain_log(peers.client_);
    ASSERT_EQ(started.interims_.size(), 1U);
    ASSERT_EQ(started.responses_.size(), 1U);
    ASSERT_EQ(started.pushes_.size(), 1U);

    for (const auto id : {interim, final, parent}) {
        EXPECT_EQ(peers.server_.submit_reset(id, refused), ruvia::http_submit_status::invalid_state);
    }
    EXPECT_FALSE(peers.server_.wants_write());
    ASSERT_TRUE(peers.server_.submit_response_head(interim, ruvia::http_response{}));
    ASSERT_EQ(peers.server_.finish_stream(final), ruvia::http_finish_status::accepted);
    ASSERT_EQ(peers.server_.submit_reset(parent, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
    peers.to_client();
    const auto result = drain_log(peers.client_);
    EXPECT_TRUE(result.ended(interim) && result.ended(final));
    ASSERT_EQ(result.closes_.size(), 1U);
    EXPECT_EQ(result.closes_.front().error(), ruvia::http2_error_code::cancel);
    EXPECT_TRUE(result.unprocessed_.empty());
}

TEST(Ruvia, http2_only_stream_scoped_alt_svc_precludes_request_replay) {
    constexpr auto refused = ruvia::http2_error_code::refused_stream;
    for (const bool goaway : {false, true}) {
        http2_pair peers;
        const auto id = peers.send_request({.method_ = "POST", .authority_ = "example.test"});
        ASSERT_TRUE(take_request_head(peers.server_));
        ASSERT_EQ(peers.server_.submit_alternative_service_advertisement(id, {}, "clear"), ruvia::http_submit_status::accepted);
        EXPECT_EQ(peers.server_.submit_reset(id, refused), ruvia::http_submit_status::invalid_state);
        peers.to_client();
        ASSERT_EQ(drain_log(peers.client_).altsvc_.size(), 1U);
        const auto result = feed_and_log(peers.client_, goaway ? goaway_frame_wire(0) : rst_stream_frame(id, refused));
        EXPECT_TRUE(result.log_.unprocessed_.empty());
        if (goaway) {
            EXPECT_EQ(peers.client_.connection_error(), ruvia::http2_error_code::protocol_error);
        } else {
            ASSERT_EQ(result.log_.closes_.size(), 1U);
            EXPECT_EQ(result.log_.closes_.front().error(), refused);
        }
    }

    http2_pair peers;
    const auto id = peers.send_request();
    ASSERT_TRUE(take_request_head(peers.server_));
    ASSERT_EQ(peers.server_.submit_alternative_service_advertisement(0, "https://example.test", "clear"), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.server_.submit_reset(id, refused), ruvia::http_submit_status::accepted);
    peers.to_client();
    EXPECT_EQ(drain_log(peers.client_).unprocessed_, (std::vector<ruvia::http_stream_id>{id}));
}

TEST(Ruvia, http2_client_push_promise_precludes_replay_of_parent_request) {
    for (const bool goaway : {false, true}) {
        http2_pair peers({.enable_push_ = true});
        const auto parent = peers.send_request({.method_ = "POST", .authority_ = "example.test"});
        ASSERT_TRUE(take_request_head(peers.server_).has_value());
        ASSERT_TRUE(peers.server_.submit_push_request(parent, {.authority_ = "example.test", .target_ = "/asset"}).has_value());
        peers.to_client();
        ASSERT_EQ(drain_log(peers.client_).pushes_.size(), 1U);

        const auto wire = goaway ? goaway_frame_wire(0) : rst_stream_frame(parent, ruvia::http2_error_code::refused_stream);
        const auto result = feed_and_log(peers.client_, wire);
        EXPECT_TRUE(result.log_.unprocessed_.empty());
        if (goaway) {
            EXPECT_EQ(result.status_, ruvia::http2_feed_status::protocol_failure);
            EXPECT_EQ(peers.client_.connection_error(), ruvia::http2_error_code::protocol_error);
        } else {
            EXPECT_EQ(result.status_, ruvia::http2_feed_status::accepted);
            ASSERT_EQ(result.log_.closes_.size(), 1U);
            EXPECT_EQ(result.log_.closes_.front().stream_id(), parent);
            EXPECT_EQ(result.log_.closes_.front().error(), ruvia::http2_error_code::refused_stream);
        }
    }
}

TEST(Ruvia, http2_canceled_push_before_settings_ack_precludes_parent_replay) {
    for (const bool goaway : {false, true}) {
        auto client = client_without_preface({.enable_push_ = false});
        const auto parent = require_http2(client.submit_request_head({.method_ = "POST", .authority_ = "example.test"}));
        (void)ruvia::test::drain_output(client);
        // Before the peer acknowledges ENABLE_PUSH=0 the promise is canceled,
        // not delivered. It still demonstrates processing of the POST.
        const auto promise = feed_and_log(client, settings_frame() + push_promise_frame(parent, 2, request_block("GET", "/asset")));
        ASSERT_EQ(promise.status_, ruvia::http2_feed_status::accepted);
        EXPECT_TRUE(promise.log_.pushes_.empty());
        EXPECT_TRUE(has_frame(take_frames(client), ruvia::http2_frame_type::rst_stream, 2));

        const auto wire = goaway ? goaway_frame_wire(0) : rst_stream_frame(parent, ruvia::http2_error_code::refused_stream);
        const auto result = feed_and_log(client, wire);
        EXPECT_TRUE(result.log_.unprocessed_.empty());
        if (goaway) {
            EXPECT_EQ(result.status_, ruvia::http2_feed_status::protocol_failure);
            EXPECT_EQ(client.connection_error(), ruvia::http2_error_code::protocol_error);
        } else {
            EXPECT_EQ(result.status_, ruvia::http2_feed_status::accepted);
            ASSERT_EQ(result.log_.closes_.size(), 1U);
            EXPECT_EQ(result.log_.closes_.front().stream_id(), parent);
            EXPECT_EQ(result.log_.closes_.front().error(), ruvia::http2_error_code::refused_stream);
        }
    }
}

TEST(Ruvia, http2_public_client_refused_stream_after_informational_is_not_unprocessed) {
    http2_pair peers;
    const auto sid = peers.send_request({.authority_ = "example.test"});
    ASSERT_TRUE(take_request_head(peers.server_).has_value());
    ASSERT_TRUE(peers.server_.submit_interim_response_head(sid, ruvia::http_interim_response_head(ruvia::http_status::early_hints)).has_value());
    peers.to_client();
    ASSERT_EQ(drain_log(peers.client_).sequence_, "I");

    const auto fed = feed_and_log(peers.client_, rst_stream_frame(sid, ruvia::http2_error_code::refused_stream));
    ASSERT_EQ(fed.log_.sequence_, "C");
    EXPECT_TRUE(fed.log_.unprocessed_.empty());
    EXPECT_EQ(fed.log_.closes_[0].error(), ruvia::http2_error_code::refused_stream);
}

TEST(Ruvia, http2_public_connect_content_length_semantics) {
    // RFC 9110 §9.3.6: 2xx CONNECT preserves Content-Length as metadata without framing the tunnel.
    for (const bool extended : {false, true}) {
        for (const std::string_view length : {"42", "not-a-number", "1, 2"}) {
            auto client = client_without_preface();
            ASSERT_EQ(feed_wire(client, settings_frame(setting_payload(ruvia::http2_setting_id::enable_connect_protocol, 1))), ruvia::http2_feed_status::accepted);
            const auto id = require_http2(extended ? client.submit_request_head({.method_ = "CONNECT", .protocol_ = "example", .authority_ = "example.test", .target_ = "/tunnel"}) : client.submit_request_head({.method_ = "CONNECT", .authority_ = "example.test:443"}));
            (void)ruvia::test::drain_output(client);
            const auto wire = make_frame(ruvia::http2_frame_type::headers, flag_end_headers, id, status_block("200", {{"content-length", length}})) + make_frame(ruvia::http2_frame_type::data, flag_end_stream, id, "tunnel bytes");
            const auto fed = feed_and_log(client, wire);
            ASSERT_EQ(fed.status_, ruvia::http2_feed_status::accepted);
            ASSERT_EQ(fed.log_.sequence_, "HTX");
            EXPECT_EQ(fed.log_.responses_[0].head_.header("content-length"), length);
            EXPECT_EQ(fed.log_.data_[0].kind_, ruvia::http_stream_data_kind::tunnel);
            EXPECT_EQ(fed.log_.text(id), "tunnel bytes");
            EXPECT_FALSE(client.stream_aborted(id));
            EXPECT_EQ(client.submit_reset(id, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        }
    }
    // Non-2xx CONNECT validates Content-Length normally.
    http2_pair peers;
    const auto id = require_http2(peers.client_.submit_request_head({.method_ = "CONNECT", .authority_ = "example.test:443"}));
    (void)ruvia::test::drain_output(peers.client_);
    ASSERT_EQ(feed_and_log(peers.client_, make_frame(ruvia::http2_frame_type::headers, flag_end_headers, id, status_block("400", {{"content-length", "not-a-number"}}))).status_, ruvia::http2_feed_status::accepted);
    EXPECT_TRUE(peers.client_.stream_aborted(id));
}

TEST(Ruvia, http2_public_asterisk_form_request_and_extended_protocol) {
    auto client = client_without_preface();
    // RFC 9113 §8.3.1: OPTIONS * may carry :authority to identify the target origin.
    EXPECT_TRUE(client.submit_request_head({.method_ = "OPTIONS", .authority_ = "example.test", .target_ = "*"}).has_value());
    EXPECT_TRUE(client.submit_request_head({.method_ = "OPTIONS", .target_ = "*"}).has_value());

    http2_pair peers;
    const std::array ws_headers{ruvia::http_header_view{"sec-websocket-version", "13"}};
    for (const std::string_view protocol : {"websocket", "connect-udp"}) {
        (void)peers.send_request({.method_ = "CONNECT", .protocol_ = protocol, .authority_ = "example.test", .target_ = "/proxy", .headers_ = protocol == "websocket" ? std::span<const ruvia::http_header_view>(ws_headers) : std::span<const ruvia::http_header_view>{}});
        const auto head = take_request_head(peers.server_);
        ASSERT_TRUE(head.has_value());
        const auto req = head->build_request();
        EXPECT_EQ(req.protocol(), protocol);
        EXPECT_EQ(ruvia::validate_http_connect_udp_request(req).has_value(), protocol != "websocket");
    }
}

TEST(Ruvia, http2_public_late_responses_after_many_client_cancellations_keep_connection) {
    auto client = ruvia::http2_connection::client({});
    ASSERT_EQ(feed_wire(client, settings_frame()), ruvia::http2_feed_status::accepted);
    (void)ruvia::test::drain_output(client);

    ruvia::http_stream_id first_canceled = 0;
    for (std::size_t i = 0; i != 2100; ++i) {
        const auto id = require_http2(client.submit_request_head({.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/canceled"}));
        if (i == 0) {
            first_canceled = id;
        }
        ASSERT_EQ(client.submit_reset(id, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        (void)ruvia::test::drain_output(client);
    }
    const auto active = require_http2(client.submit_request_head({.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/active"}));
    (void)ruvia::test::drain_output(client);

    const auto ok_block = status_block("200");
    ASSERT_EQ(feed_wire(client, make_frame(ruvia::http2_frame_type::headers, flag_end_headers, first_canceled, ok_block)), ruvia::http2_feed_status::accepted);
    EXPECT_FALSE(client.next_event());
    ASSERT_EQ(feed_wire(client, make_frame(ruvia::http2_frame_type::data, flag_end_stream, first_canceled, "late")), ruvia::http2_feed_status::accepted);
    EXPECT_FALSE(client.next_event());
    EXPECT_FALSE(client.connection_error());

    const auto fed = feed_and_log(client, make_frame(ruvia::http2_frame_type::headers, flag_end_headers | flag_end_stream, active, ok_block));
    ASSERT_EQ(fed.log_.sequence_, "HE");
    EXPECT_EQ(fed.log_.responses_[0].stream_id_, active);
    EXPECT_FALSE(client.connection_error());
}

TEST(Ruvia, http2_public_rejected_push_promise_does_not_emit_duplicate_late_rst_stream) {
    http2_pair peers({.enable_push_ = true});
    ASSERT_TRUE(peers.client_.submit_request_head({.authority_ = "example.test"}).has_value());
    (void)ruvia::test::drain_output(peers.client_);

    ASSERT_EQ(feed_wire(peers.client_, push_promise_frame(1, 2, request_block("POST", "/upload"))), ruvia::http2_feed_status::accepted);
    EXPECT_EQ(ruvia::test::drain_output(peers.client_).size(), ruvia::http2_frame_header_bytes + 4);
    EXPECT_EQ(peers.client_.submit_reset(2, ruvia::http2_error_code::protocol_error), ruvia::http_submit_status::closed);
    EXPECT_TRUE(ruvia::test::drain_output(peers.client_).empty());
}

namespace {

template <typename headers_type>
concept request_head_view_accepts_headers = requires(headers_type&& headers) { ruvia::http_request_head_view{.headers_ = std::forward<headers_type>(headers)}; };

static_assert(request_head_view_accepts_headers<const std::vector<ruvia::http_header_view>&>);
static_assert(!request_head_view_accepts_headers<std::vector<ruvia::http_header_view>>);
static_assert(!request_head_view_accepts_headers<std::array<ruvia::http_header_view, 1>>);

static_assert(ruvia::http_request_head_view{}.kind() == ruvia::http_request_head_kind::regular);
static_assert(ruvia::http_request_head_view{.method_ = "CONNECT"}.kind() == ruvia::http_request_head_kind::connect);
static_assert(ruvia::http_request_head_view{.method_ = "CONNECT", .protocol_ = "websocket"}.kind() == ruvia::http_request_head_kind::extended_connect);
static_assert(ruvia::http_request_head_view{.protocol_ = "connect-udp"}.kind() == ruvia::http_request_head_kind::protocol_upgrade);
static_assert(!ruvia::http_request_head_view{.method_ = "POST", .protocol_ = "websocket"}.kind().has_value());

}  // namespace

#endif  // defined(RUVIA_ENABLE_HTTP2)
