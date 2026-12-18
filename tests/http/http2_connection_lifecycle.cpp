#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "http2_fixture.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_codec_memory.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "support/http2_hpack_fixture.h"

namespace {

using ruvia::test::http2::append_frame;
using ruvia::test::http2::append_header_section;
using ruvia::test::http2::append_request_fields;
using ruvia::test::http2::append_response;
using ruvia::test::http2::client_preface;
using ruvia::test::http2::client_response_wire;
using ruvia::test::http2::client_without_preface;
using ruvia::test::http2::next_frame;
using ruvia::test::http2::prepared_client;
using ruvia::test::http2::read_u32;
using ruvia::test::http2::request_block;
using ruvia::test::http2::server_request_wire;
using ruvia::test::http2::server_without_preface;
using ruvia::test::http2::setting_payload;
using ruvia::test::http2::settings_frame;
using ruvia::test::http2::submit_buffered_response;
using ruvia::test::http2::take_request_head;
using ruvia::test::http2::u32_bytes;

std::string client_response_with_trailers_wire() {
    auto wire = settings_frame();
    std::string block;
    ruvia::test::hpack_encoder::encode_status(block, ruvia::http_status::ok);
    ruvia::test::hpack_encoder::encode_header(block, "x-test", "owned");
    append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 1, block);
    block.clear();
    ruvia::test::hpack_encoder::encode_header(block, "x-trace", "done");
    append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 1, block);
    return wire;
}

ruvia::http2_connection started_server() {
    auto server = ruvia::http2_connection::server({});
    auto handshake = client_preface();
    if (server.feed(handshake) != ruvia::http2_feed_status::accepted) {
        throw std::logic_error("test HTTP/2 handshake failed");
    }
    (void)ruvia::test::drain_output(server);
    return server;
}

// A complete GET head that leaves the request stream open.
void append_open_get_request(std::string& wire, std::uint32_t stream_id) {
    const auto block = request_block("GET", "/");
    append_frame(wire, ruvia::http2_frame_type::headers, 0x4, stream_id, block);
}

[[nodiscard]] std::string_view ping_payload(std::string_view frames) {
    while (const auto frame = next_frame(frames)) {
        if (frame->is(ruvia::http2_frame_type::ping) && frame->header_.flags_ == 0) {
            return frame->payload_;
        }
    }
    return {};
}

struct goaway_frame final {
    std::uint32_t last_stream_id_;
    std::uint32_t error_code_;
};

[[nodiscard]] std::optional<goaway_frame> next_goaway(std::string_view& frames) {
    while (const auto frame = next_frame(frames)) {
        if (frame->is(ruvia::http2_frame_type::goaway) && frame->payload_.size() >= 8) {
            return goaway_frame{read_u32(frame->payload_) & 0x7FFF'FFFFU, read_u32(frame->payload_.substr(4))};
        }
    }
    return std::nullopt;
}

// Every GOAWAY in whole frames.
[[nodiscard]] std::vector<goaway_frame> goaway_frames(std::string_view frames) {
    std::vector<goaway_frame> found;
    while (const auto frame = next_goaway(frames)) {
        found.push_back(*frame);
    }
    return found;
}

}  // namespace

// RFC 9113 section 6.8: an owner-initiated immediate shutdown sends one GOAWAY
// with its error code and the last peer stream processed, then ignores input.
TEST(Ruvia, http2_public_terminate_sends_goaway_with_error_code) {
    {
        auto server = started_server();
        std::string wire;
        append_open_get_request(wire, 1);
        append_open_get_request(wire, 3);
        ASSERT_EQ(server.feed(wire), ruvia::http2_feed_status::accepted);
        while (server.next_event()) {
        }
        EXPECT_FALSE(server.connection_error().has_value());

        server.terminate(ruvia::http2_error_code::enhance_your_calm);
        const auto goaways = goaway_frames(ruvia::test::drain_output(server));
        ASSERT_EQ(goaways.size(), std::size_t{1});
        EXPECT_EQ(goaways.front().last_stream_id_, 3U);
        EXPECT_EQ(goaways.front().error_code_, static_cast<std::uint32_t>(ruvia::http2_error_code::enhance_your_calm));
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::enhance_your_calm);

        // The first termination is kept; later input is refused.
        server.terminate(ruvia::http2_error_code::protocol_error);
        EXPECT_TRUE(goaway_frames(ruvia::test::drain_output(server)).empty());
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::enhance_your_calm);
        wire.clear();
        append_open_get_request(wire, 5);
        EXPECT_EQ(server.feed(wire), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.submit_ping(), ruvia::http_submit_status::closed);
    }
    {
        // NO_ERROR also ends the connection at once, unlike a graceful drain.
        auto client = client_without_preface();
        EXPECT_EQ(client.begin_drain(), ruvia::http_submit_status::accepted);
        (void)ruvia::test::drain_output(client);
        client.terminate(ruvia::http2_error_code::no_error);
        const auto goaways = goaway_frames(ruvia::test::drain_output(client));
        ASSERT_EQ(goaways.size(), std::size_t{1});
        EXPECT_EQ(goaways.front().last_stream_id_, 0U);
        EXPECT_EQ(goaways.front().error_code_, 0U);
        EXPECT_EQ(client.connection_error(), ruvia::http2_error_code::no_error);
        const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/"});
        EXPECT_FALSE(submitted.has_value());
    }
}

TEST(Ruvia, http2_public_peer_induced_stream_errors_end_in_enhance_your_calm) {
    // Each round opens a fresh stream and provokes a stream error with a trailer
    // section that lacks END_STREAM (malformed, RFC 9113 §8.1). Drained output
    // leaves only the lifetime budget (1024 resets); undrained resets trip the
    // control-frame budget first.
    for (const bool drain_each_round : {true, false}) {
        auto server = started_server();
        const std::size_t admitted_resets = drain_each_round ? 1024 : 1000;
        std::string trailer;
        ruvia::test::hpack_encoder::encode_header(trailer, "x-trailer", "1");
        std::uint32_t stream_id = 1;
        for (std::size_t round = 0; round <= admitted_resets; ++round, stream_id += 2) {
            std::string wire;
            append_open_get_request(wire, stream_id);
            append_frame(wire, ruvia::http2_frame_type::headers, 0x4, stream_id, trailer);
            const auto result = server.feed(wire);
            while (server.next_event()) {
            }
            if (round < admitted_resets) {
                EXPECT_TRUE(result == ruvia::http2_feed_status::accepted);
                EXPECT_TRUE(!server.connection_error());
            } else {
                EXPECT_TRUE(result == ruvia::http2_feed_status::protocol_failure);
                EXPECT_TRUE(server.connection_error() == ruvia::http2_error_code::enhance_your_calm);
            }
            if (drain_each_round) {
                (void)ruvia::test::drain_output(server);
            }
        }
    }
}

TEST(Ruvia, http2_public_owner_resets_and_drained_pings_do_not_consume_peer_error_budgets) {
    auto server = started_server();
    std::uint32_t stream_id = 1;
    for (std::size_t round = 0; round != 1100; ++round, stream_id += 2) {
        std::string wire;
        append_open_get_request(wire, stream_id);
        append_frame(wire, ruvia::http2_frame_type::ping, 0, 0, "keepaliv");
        EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
        auto event = server.next_event();
        auto* request = event ? event->request_head() : nullptr;
        EXPECT_TRUE(request != nullptr);
        if (request == nullptr) {
            return;
        }
        EXPECT_TRUE(server.submit_reset(stream_id, ruvia::http2_error_code::cancel) == ruvia::http_submit_status::accepted);
        while (server.next_event()) {
        }
        (void)ruvia::test::drain_output(server);
    }
    EXPECT_TRUE(!server.connection_error());
}

TEST(Ruvia, http2_public_submit_ping_keeps_one_liveness_probe_outstanding) {
    auto server = started_server();

    EXPECT_TRUE(server.submit_ping() == ruvia::http_submit_status::accepted);
    const auto probe = ruvia::test::drain_output(server);
    EXPECT_EQ(probe.size(), ruvia::http2_frame_header_bytes + 8);
    const auto payload = ping_payload(probe);
    EXPECT_EQ(payload.size(), std::size_t{8});

    // At most one probe is outstanding until its ACK arrives.
    EXPECT_TRUE(server.submit_ping() == ruvia::http_submit_status::accepted);
    EXPECT_TRUE(!server.wants_write());

    std::string ack;
    append_frame(ack, ruvia::http2_frame_type::ping, 0x1, 0, payload);
    EXPECT_TRUE(server.feed(ack) == ruvia::http2_feed_status::accepted);
    EXPECT_TRUE(!server.next_event());
    EXPECT_TRUE(!server.draining());
    EXPECT_TRUE(server.submit_ping() == ruvia::http_submit_status::accepted);
    EXPECT_TRUE(ruvia::test::drain_output(server) == probe);

    // The graceful-drain PING carries a different payload, so neither ACK can
    // complete the other's round trip.
    EXPECT_EQ(server.begin_drain(), ruvia::http_submit_status::accepted);
    const auto drain_frames = ruvia::test::drain_output(server);
    const auto drain_payload = ping_payload(drain_frames);
    EXPECT_EQ(drain_payload.size(), std::size_t{8});
    EXPECT_TRUE(drain_payload != payload);

    std::string invalid;
    append_frame(invalid, ruvia::http2_frame_type::ping, 0, 1, "12345678");
    EXPECT_TRUE(server.feed(invalid) == ruvia::http2_feed_status::protocol_failure);
    EXPECT_TRUE(server.submit_ping() == ruvia::http_submit_status::closed);
}

namespace {

enum class non_progress_frame_kind : std::uint8_t {
    empty_data,
    window_update,
    ping,
    unsolicited_ping_ack,
    settings,
    priority,
    priority_update,
    unknown_extension,
};

// One received frame that cannot advance a stream; stream 1 is an open request.
void append_non_progress_frame(std::string& wire, non_progress_frame_kind kind) {
    switch (kind) {
        case non_progress_frame_kind::empty_data:
            append_frame(wire, ruvia::http2_frame_type::data, 0, 1, {});
            return;
        case non_progress_frame_kind::window_update:
            append_frame(wire, ruvia::http2_frame_type::window_update, 0, 0, std::string_view("\x00\x00\x00\x01", 4));
            return;
        case non_progress_frame_kind::ping:
            append_frame(wire, ruvia::http2_frame_type::ping, 0, 0, "keepaliv");
            return;
        case non_progress_frame_kind::unsolicited_ping_ack:
            append_frame(wire, ruvia::http2_frame_type::ping, 0x1, 0, "notoursx");
            return;
        case non_progress_frame_kind::settings:
            append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
            return;
        case non_progress_frame_kind::priority:
            append_frame(wire, ruvia::http2_frame_type::priority, 0, 1, std::string_view("\x00\x00\x00\x00\x0f", 5));
            return;
        case non_progress_frame_kind::priority_update:
            append_frame(wire, ruvia::http2_frame_type::priority_update, 0, 0, std::string_view("\x00\x00\x00\x01u=2", 7));
            return;
        case non_progress_frame_kind::unknown_extension:
            append_frame(wire, static_cast<ruvia::http2_frame_type>(0xfa), 0, 0, "grease");
            return;
    }
}

// Feeds one frame, then drains events and output so neither the event queue
// nor the undrained control-frame budget is involved.
[[nodiscard]] ruvia::http2_feed_status feed_drained(ruvia::http2_connection& connection, std::string_view wire, std::string& output) {
    const auto result = connection.feed(wire);
    while (connection.next_event()) {
    }
    ruvia::test::drain_output(connection, output);
    return result;
}

}  // namespace

// nghttp2's glitch limiter has no clock here; a count of frames that advance
// no stream ends a flood of them with GOAWAY(ENHANCE_YOUR_CALM).
TEST(Ruvia, http2_public_non_progress_frame_floods_end_in_enhance_your_calm) {
    for (const auto kind : {non_progress_frame_kind::empty_data, non_progress_frame_kind::window_update, non_progress_frame_kind::ping, non_progress_frame_kind::unsolicited_ping_ack, non_progress_frame_kind::settings, non_progress_frame_kind::priority, non_progress_frame_kind::priority_update, non_progress_frame_kind::unknown_extension}) {
        SCOPED_TRACE(static_cast<int>(kind));
        auto server = started_server();
        std::string output;
        std::string request;
        append_open_get_request(request, 1);
        ASSERT_EQ(server.feed(request), ruvia::http2_feed_status::accepted);
        // Stream 1 stays open until answered or reset; frames for a stream
        // nghttp2 retired never reach the budget.
        auto head = server.next_event();
        ASSERT_TRUE(head.has_value() && head->request_head() != nullptr);
        ruvia::test::drain_output(server, output);
        std::string frame;
        append_non_progress_frame(frame, kind);
        for (std::size_t count = 0; count != 1000; ++count) {
            ASSERT_EQ(feed_drained(server, frame, output), ruvia::http2_feed_status::accepted);
        }
        EXPECT_FALSE(server.connection_error().has_value());
        output.clear();
        EXPECT_EQ(feed_drained(server, frame, output), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::enhance_your_calm);
        const auto goaways = goaway_frames(output);
        ASSERT_EQ(goaways.size(), std::size_t{1});
        EXPECT_EQ(goaways.front().error_code_, static_cast<std::uint32_t>(ruvia::http2_error_code::enhance_your_calm));
    }
}

TEST(Ruvia, http2_public_stream_progress_refunds_non_progress_frame_budget) {
    auto server = ruvia::http2_connection::server({.max_non_progress_frames_ = 20});
    std::string output;
    auto handshake = client_preface();
    ASSERT_EQ(feed_drained(server, handshake, output), ruvia::http2_feed_status::accepted);
    EXPECT_EQ(server.received_stream_progress(), 0U);

    // Periodic keepalive PINGs and WINDOW_UPDATEs between completed exchanges
    // stay within a budget they exceed many times over in total.
    std::uint32_t stream_id = 1;
    const auto block = request_block("GET", "/");
    for (std::size_t round = 0; round != 200; ++round, stream_id += 2) {
        std::string wire;
        append_frame(wire, ruvia::http2_frame_type::headers, 0x5, stream_id, block);
        for (std::size_t ping = 0; ping != 10; ++ping) {
            append_non_progress_frame(wire, non_progress_frame_kind::ping);
        }
        append_non_progress_frame(wire, non_progress_frame_kind::window_update);
        const auto progress = server.received_stream_progress();
        ASSERT_EQ(server.feed(wire), ruvia::http2_feed_status::accepted);
        EXPECT_GT(server.received_stream_progress(), progress);
        auto event = server.next_event();
        auto* head = event ? event->request_head() : nullptr;
        ASSERT_NE(head, nullptr);
        ruvia::http_response response;
        response.static_body(ruvia::static_text{"ok"});
        ASSERT_EQ(submit_buffered_response(server, stream_id, response), ruvia::http_submit_status::accepted);
        while (server.next_event()) {
        }
        ruvia::test::drain_output(server, output);
    }
    EXPECT_FALSE(server.connection_error().has_value());

    // Frames that advance nothing never count as stream progress, and the
    // budget alone ends a run of them.
    const auto progress = server.received_stream_progress();
    std::string frame;
    append_non_progress_frame(frame, non_progress_frame_kind::ping);
    for (std::size_t count = 0; count != 20; ++count) {
        ASSERT_EQ(feed_drained(server, frame, output), ruvia::http2_feed_status::accepted);
    }
    EXPECT_EQ(server.received_stream_progress(), progress);
    EXPECT_EQ(feed_drained(server, frame, output), ruvia::http2_feed_status::protocol_failure);
    EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::enhance_your_calm);
}

TEST(Ruvia, http2_public_own_ping_acks_are_free_and_zero_non_progress_budget_is_rejected) {
    // The ACK of this endpoint's own PING answers a probe; it is not charged.
    auto server = ruvia::http2_connection::server({.max_non_progress_frames_ = 1});
    std::string output;
    auto handshake = client_preface();
    ASSERT_EQ(feed_drained(server, handshake, output), ruvia::http2_feed_status::accepted);
    for (std::size_t round = 0; round != 5; ++round) {
        ASSERT_EQ(server.submit_ping(), ruvia::http_submit_status::accepted);
        std::string ack;
        append_frame(ack, ruvia::http2_frame_type::ping, 0x1, 0, ping_payload(ruvia::test::drain_output(server)));
        ASSERT_EQ(feed_drained(server, ack, output), ruvia::http2_feed_status::accepted);
    }
    EXPECT_FALSE(server.connection_error().has_value());

    EXPECT_THROW((void)ruvia::http2_connection::server({.max_non_progress_frames_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http2_connection::client({.max_non_progress_frames_ = 0}), std::invalid_argument);
}

TEST(Ruvia, http2_public_bounds_malformed_request_stream_resets_per_connection) {
    auto server = server_without_preface();

    auto handshake = client_preface();
    EXPECT_TRUE(server.feed(handshake) == ruvia::http2_feed_status::accepted);
    (void)ruvia::test::drain_output(server);

    std::string malformed;
    ruvia::test::hpack_encoder::encode_header(malformed, ":method", "GET");
    ruvia::test::hpack_encoder::encode_header(malformed, ":scheme", "https");
    ruvia::test::hpack_encoder::encode_header(malformed, ":authority", "example.test");
    std::uint32_t next_stream_id = 1;
    for (std::uint32_t index = 0; index != 32; ++index) {
        std::string frame;
        append_frame(frame, ruvia::http2_frame_type::headers, 0x5, next_stream_id, malformed);
        next_stream_id += 2;
        const auto result = server.feed(frame);
        while (server.next_event()) {
        }
        (void)ruvia::test::drain_output(server);
        if (index + 1 == 32) {
            EXPECT_TRUE(result == ruvia::http2_feed_status::protocol_failure);
            EXPECT_TRUE(server.connection_error() == ruvia::http2_error_code::enhance_your_calm);
        } else {
            EXPECT_TRUE(result == ruvia::http2_feed_status::accepted);
            EXPECT_TRUE(!server.connection_error());
        }

        if (index == 15) {
            std::string valid(malformed);
            ruvia::test::hpack_encoder::encode_header(valid, ":path", "/");
            std::string valid_frame;
            append_frame(valid_frame, ruvia::http2_frame_type::headers, 0x5, next_stream_id, valid);
            const auto valid_stream_id = next_stream_id;
            next_stream_id += 2;
            EXPECT_TRUE(server.feed(valid_frame) == ruvia::http2_feed_status::accepted);
            auto request = server.next_event();
            EXPECT_TRUE(request && request->request_head());
            const auto end = server.next_event();
            EXPECT_TRUE(end && end->message_end());
            if (request && request->request_head()) {
                ruvia::http_response response;
                response.status(ruvia::http_status::no_content);
                const auto submitted = server.submit_response_head(valid_stream_id, response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response));
                EXPECT_TRUE(submitted.has_value());
            }
            (void)ruvia::test::drain_output(server);
        }
    }
}

TEST(Ruvia, http2_public_malformed_response_streams_do_not_consume_server_abuse_budget) {
    auto client = ruvia::http2_connection::client({});
    auto settings = settings_frame();
    EXPECT_TRUE(client.feed(settings) == ruvia::http2_feed_status::accepted);

    std::array<ruvia::http_stream_id, 32> stream_ids{};
    for (auto& stream_id : stream_ids) {
        const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/"});
        EXPECT_TRUE(submitted.has_value());
        if (submitted) {
            stream_id = *submitted;
        }
    }
    (void)ruvia::test::drain_output(client);

    std::string malformed;
    ruvia::test::hpack_encoder::encode_header(malformed, "content-type", "text/plain");
    for (const auto stream_id : stream_ids) {
        std::string frame;
        append_frame(frame, ruvia::http2_frame_type::headers, 0x5, stream_id, malformed);
        EXPECT_TRUE(client.feed(frame) == ruvia::http2_feed_status::accepted);
        while (client.next_event()) {
        }
        (void)ruvia::test::drain_output(client);
        EXPECT_TRUE(!client.connection_error());
    }
}

TEST(Ruvia, http2_public_data_submission_stops_after_connection_failure) {
    for (const bool blocked_window : {false, true}) {
        for (const auto end_stream : {ruvia::http_stream_end::keep_open, ruvia::http_stream_end::end_stream}) {
            auto client = ruvia::http2_connection::client({});
            const auto settings = blocked_window ? settings_frame(setting_payload(ruvia::http2_setting_id::initial_window_size, 0)) : settings_frame();
            EXPECT_TRUE(client.feed(settings) == ruvia::http2_feed_status::accepted);
            const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()});
            EXPECT_TRUE(submitted.has_value());
            if (!submitted) {
                continue;
            }
            const auto stream_id = *submitted;
            (void)ruvia::test::drain_output(client);

            std::string invalid_ping;
            append_frame(invalid_ping, ruvia::http2_frame_type::ping, 0, 0, {});
            EXPECT_TRUE(client.feed(invalid_ping) == ruvia::http2_feed_status::protocol_failure);
            EXPECT_TRUE(client.connection_error() == ruvia::http2_error_code::frame_size_error);
            (void)ruvia::test::drain_output(client);
            const auto before = client.send_window_state(stream_id);
            const auto payload = end_stream == ruvia::http_stream_end::end_stream ? std::string_view{} : std::string_view("content");
            EXPECT_TRUE(client.submit_data(stream_id, payload, end_stream, 65535).status_ == ruvia::http_data_submit_status::closed);
            EXPECT_TRUE(client.finish_request(stream_id) == ruvia::http_finish_status::closed);
            EXPECT_TRUE(!client.wants_write());
            EXPECT_EQ(client.pending_data_output_bytes(stream_id), std::size_t{0});
            const auto after = client.send_window_state(stream_id);
            if (before && after) {
                EXPECT_EQ(after->connection_window_, before->connection_window_);
                EXPECT_EQ(after->stream_window_, before->stream_window_);
            }
        }
    }
}

TEST(Ruvia, http2_public_data_submission_continues_existing_stream_during_graceful_drain) {
    for (const bool peer_goaway : {false, true}) {
        auto client = ruvia::http2_connection::client({});
        auto settings = settings_frame();
        EXPECT_TRUE(client.feed(settings) == ruvia::http2_feed_status::accepted);
        const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()});
        EXPECT_TRUE(submitted.has_value());
        if (!submitted) {
            continue;
        }
        const auto stream_id = *submitted;
        if (peer_goaway) {
            constexpr std::array<char, 8> payload{0, 0, 0, 1, 0, 0, 0, 0};
            std::string goaway;
            append_frame(goaway, ruvia::http2_frame_type::goaway, 0, 0, std::string_view(payload.data(), payload.size()));
            EXPECT_TRUE(client.feed(goaway) == ruvia::http2_feed_status::accepted);
        } else {
            EXPECT_EQ(client.begin_drain(), ruvia::http_submit_status::accepted);
        }
        EXPECT_TRUE(!client.connection_error());
        (void)ruvia::test::drain_output(client);
        EXPECT_TRUE(client.submit_data(stream_id, "content", ruvia::http_stream_end::end_stream, 65535).status_ == ruvia::http_data_submit_status::complete);
        EXPECT_EQ(client.pending_data_output_bytes(stream_id), std::size_t{7});
    }
}

TEST(Ruvia, http2_public_response_submission_stops_after_connection_failure) {
    for (const bool body_open : {false, true}) {
        {
            auto server = ruvia::http2_connection::server({});
            const auto wire = server_request_wire({});
            EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
            auto request = server.next_event();
            auto* head = request ? request->request_head() : nullptr;
            EXPECT_TRUE(head != nullptr);
            if (head == nullptr) {
                continue;
            }
            while (server.next_event()) {
            }
            if (body_open) {
                ruvia::http_response response;
                EXPECT_TRUE(server.submit_streaming_response_head(1, std::move(response)).has_value());
            }
            ruvia::http_response buffered;
            buffered.body("response");
            const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::post, buffered);
            ruvia::http_response streamed;
            const ruvia::http_interim_response_head interim(ruvia::http_status::continue_);
            const std::array fields{ruvia::http_header_view{"x-final", "done"}};
            const auto trailers = ruvia::validate_http_response_trailers(fields);
            const auto built_request = head->build_request();
            const auto validation = server.validate_websocket_handshake(1, built_request);
            (void)ruvia::test::drain_output(server);
            std::string invalid_ping;
            append_frame(invalid_ping, ruvia::http2_frame_type::ping, 0, 0, {});
            EXPECT_TRUE(server.feed(invalid_ping) == ruvia::http2_feed_status::protocol_failure);
            (void)ruvia::test::drain_output(server);
            const auto buffered_head = server.submit_response_head(1, buffered, plan);
            EXPECT_TRUE(!buffered_head && buffered_head.error() == ruvia::http_response_head_error::closed);
            const auto streamed_head = server.submit_streaming_response_head(1, std::move(streamed), ruvia::http_response_trailer_intent::none);
            EXPECT_TRUE(!streamed_head && streamed_head.error() == ruvia::http_response_head_error::closed);
            EXPECT_TRUE(submit_buffered_response(server, 1, buffered) == ruvia::http_submit_status::closed);
            EXPECT_TRUE(server.submit_connect_response_head(1, buffered) == ruvia::http_submit_status::closed);
            EXPECT_TRUE(server.submit_interim_response_head(1, interim) == ruvia::http_submit_status::closed);
            EXPECT_TRUE(server.finish_response(1, trailers) == ruvia::http_finish_status::closed);
            const auto websocket = server.submit_websocket_handshake(1, built_request, validation, {});
            EXPECT_TRUE(!websocket && websocket.error() == ruvia::http_response_head_error::closed);
            EXPECT_EQ(head->request_view().path_, std::string_view("/upload"));
            EXPECT_TRUE(!server.wants_write());
        }
    }
}

TEST(Ruvia, http2_public_failed_connection_releases_request_and_data_credit_without_output) {
    auto server = ruvia::http2_connection::server({});
    const auto block = request_block("POST", "/upload");
    auto wire = client_preface();
    // Acknowledged SETTINGS put the advertised 1 MiB stream window in force.
    append_frame(wire, ruvia::http2_frame_type::settings, 0x1, 0, {});
    append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 1, block);
    const std::string payload(16384, 'x');
    for (std::size_t index = 0; index < 32; ++index) {
        append_frame(wire, ruvia::http2_frame_type::data, 0, 1, payload);
    }
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
    auto request = server.next_event();
    auto* head = request ? request->request_head() : nullptr;
    EXPECT_TRUE(head != nullptr);
    if (head == nullptr) {
        return;
    }
    std::optional<ruvia::http_received_data_credit> credit;
    while (auto event = server.next_event()) {
        if (auto* body = event->data()) {
            if (credit) {
                credit->merge(std::move(*body).take_credit());
            } else {
                credit.emplace(std::move(*body).take_credit());
            }
        }
    }
    EXPECT_TRUE(credit && credit->valid());
    if (!credit) {
        return;
    }
    (void)ruvia::test::drain_output(server);
    wire.clear();
    append_frame(wire, ruvia::http2_frame_type::ping, 0, 0, {});
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::protocol_failure);
    (void)ruvia::test::drain_output(server);
    EXPECT_TRUE(server.submit_reset(1, ruvia::http2_error_code::cancel) == ruvia::http_submit_status::accepted);
    credit.reset();
    EXPECT_EQ(head->request_view().path_, std::string_view("/upload"));
    EXPECT_TRUE(server.stream_aborted(1));
    EXPECT_TRUE(!server.wants_write());
}

TEST(Ruvia, http2_public_failed_connection_retires_peer_finished_tunnel) {
    {
        auto client = ruvia::http2_connection::client({});
        const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "example.test:443"});
        EXPECT_TRUE(submitted.has_value());
        if (!submitted) {
            return;
        }
        const auto stream_id = *submitted;
        auto wire = settings_frame();
        std::string block;
        ruvia::test::hpack_encoder::encode_status(block, ruvia::http_status::ok);
        append_frame(wire, ruvia::http2_frame_type::headers, 0x4, stream_id, block);
        append_frame(wire, ruvia::http2_frame_type::data, 0x1, stream_id, {});
        EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
        EXPECT_TRUE(client.next_event().has_value());
        const auto ended = client.next_event();
        EXPECT_TRUE(ended && ended->tunnel_end());
        EXPECT_TRUE(client.send_window_state(stream_id).has_value());
        (void)ruvia::test::drain_output(client);
        wire.clear();
        append_frame(wire, ruvia::http2_frame_type::ping, 0, 0, {});
        EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::protocol_failure);
        const auto terminal_output = ruvia::test::drain_output(client);
        const auto frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(terminal_output));
        EXPECT_TRUE(frame && frame->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::goaway));
        if (frame) {
            EXPECT_EQ(terminal_output.size(), ruvia::http2_frame_header_bytes + frame->length_);
        }
        EXPECT_TRUE(!client.send_window_state(stream_id));
        EXPECT_TRUE(client.stream_aborted(stream_id));
        EXPECT_TRUE(!client.wants_write());
    }
}

TEST(Ruvia, http2_public_client_accepts_long_informational_sequence_before_final_response) {
    auto client = prepared_client();
    auto wire = settings_frame();
    std::string block;
    ruvia::test::hpack_encoder::encode_header(block, ":status", "103");
    ruvia::test::hpack_encoder::encode_header(block, "link", "</asset>; rel=preload");
    constexpr std::size_t informational_count = 300;
    for (std::size_t index = 0; index < informational_count; ++index) {
        append_header_section(wire, 1, block, false, false);
    }
    append_response(wire, 1, "200", "final body");
    EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
    for (std::size_t index = 0; index < informational_count; ++index) {
        const auto event = client.next_event();
        const auto* informational = event ? event->informational_head() : nullptr;
        EXPECT_TRUE(informational != nullptr);
        if (informational == nullptr) {
            return;
        }
        EXPECT_EQ(informational->stream_id(), std::uint32_t{1});
        EXPECT_EQ(informational->head().status().value(), std::uint16_t{103});
        const auto fields = informational->head().headers();
        EXPECT_EQ(fields.size(), std::size_t{1});
        if (fields.size() == 1) {
            EXPECT_TRUE(fields.front().name() == "link");
            EXPECT_TRUE(fields.front().value() == "</asset>; rel=preload");
        }
    }
    const auto head = client.next_event();
    EXPECT_TRUE(head && head->response_head());
    if (head && head->response_head()) {
        EXPECT_EQ(head->response_head()->stream_id(), std::uint32_t{1});
        EXPECT_TRUE(head->response_head()->head().status() == ruvia::http_status::ok);
    }
    const auto body = client.next_event();
    EXPECT_TRUE(body && body->data());
    if (body && body->data()) {
        EXPECT_EQ(body->data()->stream_id(), std::uint32_t{1});
        EXPECT_TRUE(body->data()->text() == "final body");
    }
    const auto end = client.next_event();
    EXPECT_TRUE(end && end->message_end());
    if (end && end->message_end()) {
        EXPECT_EQ(end->message_end()->stream_id(), std::uint32_t{1});
        EXPECT_TRUE(end->message_end()->trailers().empty());
        EXPECT_TRUE(end->message_end()->content_semantics() == ruvia::http_message_content_semantics::content);
    }
    EXPECT_TRUE(!client.next_event());
    EXPECT_TRUE(!client.connection_error());
}

TEST(Ruvia, http2_public_informational_metadata_does_not_frame_or_leak_into_final_responses) {
    for (const std::string_view length : {"0", "123"}) {
        auto client = prepared_client();
        const auto following = client.submit_request_head(ruvia::http_request_head_view{.authority_ = "example.test"});
        EXPECT_TRUE(following && *following == 3);
        auto wire = settings_frame();
        std::string block;
        ruvia::test::hpack_encoder::encode_header(block, ":status", "103");
        ruvia::test::hpack_encoder::encode_header(block, "content-length", length);
        ruvia::test::hpack_encoder::encode_header(block, "trailer", "x-checksum");
        ruvia::test::hpack_encoder::encode_header(block, "date", "Sun, 06 Nov 1994 08:49:37 GMT");
        ruvia::test::hpack_encoder::encode_header(block, "date", "Mon, 07 Nov 1994 08:49:37 GMT");
        append_header_section(wire, 1, block, false, true);
        append_response(wire, 1, "200", "abc");
        append_response(wire, 3, "200", "next");
        EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
        const auto event = client.next_event();
        const auto* info = event ? event->informational_head() : nullptr;
        EXPECT_TRUE(info != nullptr);
        if (info == nullptr) {
            continue;
        }
        EXPECT_EQ(info->stream_id(), std::uint32_t{1});
        EXPECT_EQ(info->head().status().value(), std::uint16_t{103});
        const auto fields = info->head().headers();
        EXPECT_EQ(fields.size(), std::size_t{4});
        if (fields.size() != 4) {
            continue;
        }
        EXPECT_EQ(fields[0].name(), "content-length");
        EXPECT_EQ(fields[0].value(), length);
        EXPECT_EQ(fields[1].name(), "trailer");
        EXPECT_EQ(fields[1].value(), "x-checksum");
        const auto consume_response = [&](std::uint32_t stream_id, std::string_view expected) {
            const auto head = client.next_event();
            EXPECT_TRUE(head && head->response_head());
            if (head && head->response_head()) {
                EXPECT_EQ(head->response_head()->stream_id(), stream_id);
                EXPECT_TRUE(head->response_head()->head().status() == ruvia::http_status::ok);
                EXPECT_TRUE(head->response_head()->head().headers().empty());
            }
            auto body = client.next_event();
            auto* chunk = body ? body->data() : nullptr;
            EXPECT_TRUE(chunk != nullptr);
            if (chunk != nullptr) {
                EXPECT_EQ(chunk->stream_id(), stream_id);
                EXPECT_EQ(chunk->text(), expected);
                (void)std::move(*chunk).take_credit();
            }
            const auto end = client.next_event();
            EXPECT_TRUE(end && end->message_end() && end->message_end()->stream_id() == stream_id);
            if (end && end->message_end()) {
                EXPECT_TRUE(end->message_end()->trailers().empty());
            }
        };
        consume_response(1, "abc");
        consume_response(3, "next");
        EXPECT_EQ(fields[2].name(), "date");
        EXPECT_EQ(fields[2].value(), "Sun, 06 Nov 1994 08:49:37 GMT");
        EXPECT_EQ(fields[3].name(), "date");
        EXPECT_EQ(fields[3].value(), "Mon, 07 Nov 1994 08:49:37 GMT");
        EXPECT_TRUE(!client.next_event());
        EXPECT_TRUE(!client.connection_error());
    }
}

TEST(Ruvia, http2_public_client_rejects_goaway_excluding_informational_response) {
    for (const std::size_t informational_count : {std::size_t{1}, std::size_t{256}}) {
        auto client = prepared_client();
        auto wire = settings_frame();
        std::string block;
        ruvia::test::hpack_encoder::encode_header(block, ":status", "103");
        for (std::size_t index = 0; index < informational_count; ++index) {
            append_header_section(wire, 1, block, false, false);
        }
        EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
        for (std::size_t index = 0; index < informational_count; ++index) {
            const auto event = client.next_event();
            const auto* informational = event ? event->informational_head() : nullptr;
            EXPECT_TRUE(informational != nullptr);
            if (informational == nullptr) {
                return;
            }
            EXPECT_EQ(informational->stream_id(), std::uint32_t{1});
            EXPECT_EQ(informational->head().status().value(), std::uint16_t{103});
        }
        EXPECT_TRUE(!client.next_event());
        EXPECT_TRUE(!client.connection_error());
        (void)ruvia::test::drain_output(client);
        wire.clear();
        constexpr std::array<char, 8> payload{};
        append_frame(wire, ruvia::http2_frame_type::goaway, 0, 0, std::string_view(payload.data(), payload.size()));
        EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::protocol_failure);
        EXPECT_TRUE(client.connection_error() == ruvia::http2_error_code::protocol_error);
        // A request_unprocessed event would incorrectly authorize replay.
        EXPECT_TRUE(!client.next_event());
        const auto output = ruvia::test::drain_output(client);
        const auto frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(output));
        EXPECT_TRUE(frame && frame->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::goaway));
    }
}

TEST(Ruvia, http2_public_client_rejects_informational_response_with_end_stream) {
    for (const auto status : {std::string_view("100"), std::string_view("103")}) {
        auto client = prepared_client();
        auto wire = settings_frame();
        std::string block;
        ruvia::test::hpack_encoder::encode_header(block, ":status", status);
        append_header_section(wire, 1, block, true, false);
        EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
        const auto event = client.next_event();
        const auto* closed = event ? event->stream_closed() : nullptr;
        EXPECT_TRUE(closed != nullptr);
        if (closed != nullptr) {
            EXPECT_EQ(closed->stream_id(), std::uint32_t{1});
            EXPECT_TRUE(closed->source() == ruvia::http_stream_close_source::local);
            EXPECT_TRUE(closed->try_http2_error() == ruvia::http2_error_code::protocol_error);
        }
        EXPECT_TRUE(!client.next_event());
        EXPECT_TRUE(!client.connection_error());
    }
}

TEST(Ruvia, http2_public_response_head_and_trailers_are_owned_by_events) {
    auto client = prepared_client();
    auto wire = client_response_with_trailers_wire();
    EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);

    auto head_event = client.next_event();
    EXPECT_TRUE(head_event && head_event->response_head() != nullptr);
    auto owned_head = std::move(*head_event->response_head()).take_head();
    EXPECT_TRUE(owned_head.status() == ruvia::http_status::ok);
    EXPECT_TRUE(owned_head.headers().size() == 1);
    EXPECT_TRUE(owned_head.headers().front().name() == "x-test");

    auto end_event = client.next_event();
    EXPECT_TRUE(end_event && end_event->message_end() != nullptr);
    EXPECT_TRUE(end_event->message_end()->trailers().size() == 1);
    auto owned_trailers_value = std::move(*end_event->message_end()).take_trailers();
    EXPECT_TRUE(owned_trailers_value.size() == 1);
    EXPECT_TRUE(owned_trailers_value.front().name() == "x-trace");
    EXPECT_TRUE(owned_trailers_value.front().value() == "done");

    auto replacement = ruvia::http2_connection::client({});
    client = std::move(replacement);
    EXPECT_TRUE(owned_head.headers().front().value() == "owned");
    EXPECT_TRUE(owned_trailers_value.front().value() == "done");
}

// RFC 9110 section 6.5.1 binds only the sender: a received response trailer
// that is not permitted as a trailer is discarded, while a connection-specific
// field keeps the stream malformed (RFC 9113 section 8.2.2).
TEST(Ruvia, http2_public_client_discards_response_trailers_not_permitted_as_trailers) {
    for (const std::string_view name : {"content-type", "date", "connection"}) {
        const bool malformed = name == "connection";
        auto client = prepared_client();
        auto wire = settings_frame();
        append_response(wire, 1, "200", "abc", name, "text/plain");
        EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
        unsigned ends = 0;
        unsigned resets = 0;
        std::size_t trailers = 1;
        while (auto event = client.next_event()) {
            if (auto* chunk = event->data()) {
                (void)std::move(*chunk).take_credit();
            } else if (const auto* end = event->message_end()) {
                ++ends;
                trailers = end->trailers().size();
            } else if (const auto* closed = event->stream_closed()) {
                resets += closed->try_http2_error() == ruvia::http2_error_code::protocol_error;
            }
        }
        EXPECT_EQ(ends, malformed ? 0U : 1U);
        EXPECT_EQ(resets, malformed ? 1U : 0U);
        if (!malformed) {
            EXPECT_EQ(trailers, std::size_t{0});
        }
        EXPECT_TRUE(!client.connection_error());
    }
}

// RFC 9110 section 15: a received :status 000..099 or 600..999 is processed as
// 5xx.
TEST(Ruvia, http2_public_client_processes_out_of_range_status_as_server_error) {
    for (const auto& [status, value] : {std::pair{std::string_view("600"), 600}, std::pair{std::string_view("099"), 99}, std::pair{std::string_view("000"), 0}}) {
        auto client = prepared_client();
        auto wire = settings_frame();
        append_response(wire, 1, status);
        EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
        auto head_event = client.next_event();
        EXPECT_TRUE(head_event && head_event->response_head() != nullptr);
        if (head_event && head_event->response_head() != nullptr) {
            const auto head = std::move(*head_event->response_head()).take_head();
            EXPECT_TRUE(head.status() == ruvia::http_status::internal_server_error);
            EXPECT_EQ(head.received_status().value(), value);
        }
        EXPECT_TRUE(!client.connection_error());
    }
}

TEST(Ruvia, http2_public_single_and_fragmented_request_fields_are_owned_and_keep_hpack_indexes) {
    const std::string head_name = "x-request-" + std::string(48, 'h');
    const std::string trailer_name = "x-request-" + std::string(48, 't');
    const std::string head_value(256, 'h');
    const std::string trailer_value(256, 't');
    for (const bool fragmented : {false, true}) {
        auto server = ruvia::http2_connection::server({});
        auto head = request_block("GET", "/owned");
        const auto field_offset = head.size();
        ruvia::test::hpack_encoder::encode_header(head, head_name, head_value);
        head[field_offset] = static_cast<char>(0x40);  // Literal with incremental indexing.
        std::string trailer;
        ruvia::test::hpack_encoder::encode_header(trailer, trailer_name, trailer_value);
        trailer[0] = static_cast<char>(0x40);
        auto wire = client_preface();
        append_header_section(wire, 1, head, false, fragmented);
        append_header_section(wire, 1, trailer, true, fragmented);
        EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
        std::fill(wire.begin(), wire.end(), '#');
        auto request = server.next_event();
        EXPECT_TRUE(request && request->request_head());
        if (!request || !request->request_head()) {
            continue;
        }
        const auto received = request->request_head()->build_request();
        EXPECT_TRUE(received.target() == "/owned");
        EXPECT_TRUE(received.header(head_name) == head_value);
        auto end = server.next_event();
        EXPECT_TRUE(end && end->message_end());
        if (!end || !end->message_end()) {
            continue;
        }
        EXPECT_EQ(end->message_end()->trailers().size(), std::size_t{1});
        EXPECT_TRUE(end->message_end()->trailers().front().name() == trailer_name);
        EXPECT_TRUE(end->message_end()->trailers().front().value() == trailer_value);

        head.resize(field_offset);
        head.push_back(static_cast<char>(0xbf));     // Older head field: dynamic index 63.
        trailer.assign(1, static_cast<char>(0xbe));  // Newest trailer field: dynamic index 62.
        wire.clear();
        append_header_section(wire, 3, head, false, fragmented);
        append_header_section(wire, 3, trailer, true, fragmented);
        EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
        std::fill(wire.begin(), wire.end(), '#');
        auto indexed_request = server.next_event();
        EXPECT_TRUE(indexed_request && indexed_request->request_head());
        if (indexed_request && indexed_request->request_head()) {
            const auto indexed_req = indexed_request->request_head()->build_request();
            EXPECT_TRUE(indexed_req.header(head_name) == head_value);
        }
        auto indexed_end = server.next_event();
        EXPECT_TRUE(indexed_end && indexed_end->message_end());
        if (indexed_end && indexed_end->message_end()) {
            EXPECT_EQ(indexed_end->message_end()->trailers().size(), std::size_t{1});
            EXPECT_TRUE(indexed_end->message_end()->trailers().front().name() == trailer_name);
            EXPECT_TRUE(indexed_end->message_end()->trailers().front().value() == trailer_value);
        }
        EXPECT_TRUE(received.header(head_name) == head_value);
        EXPECT_TRUE(end->message_end()->trailers().front().value() == trailer_value);
    }
}

TEST(Ruvia, http2_public_single_and_fragmented_response_fields_are_owned_and_keep_hpack_indexes) {
    const std::string head_name = "x-response-" + std::string(48, 'h');
    const std::string trailer_name = "x-response-" + std::string(48, 't');
    const std::string head_value(256, 'h');
    const std::string trailer_value(256, 't');
    for (const bool fragmented : {false, true}) {
        auto client = prepared_client();
        const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/two"});
        EXPECT_TRUE(submitted.has_value());
        std::string head;
        ruvia::test::hpack_encoder::encode_status(head, ruvia::http_status::ok);
        const auto field_offset = head.size();
        ruvia::test::hpack_encoder::encode_header(head, head_name, head_value);
        head[field_offset] = static_cast<char>(0x40);
        std::string trailer;
        ruvia::test::hpack_encoder::encode_header(trailer, trailer_name, trailer_value);
        trailer[0] = static_cast<char>(0x40);
        auto wire = settings_frame();
        append_header_section(wire, 1, head, false, fragmented);
        append_header_section(wire, 1, trailer, true, fragmented);
        EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
        std::fill(wire.begin(), wire.end(), '#');
        auto response = client.next_event();
        EXPECT_TRUE(response && response->response_head());
        if (!response || !response->response_head()) {
            continue;
        }
        auto owned_head = std::move(*response->response_head()).take_head();
        EXPECT_TRUE(owned_head.status() == ruvia::http_status::ok);
        EXPECT_EQ(owned_head.headers().size(), std::size_t{1});
        EXPECT_TRUE(owned_head.headers().front().name() == head_name);
        EXPECT_TRUE(owned_head.headers().front().value() == head_value);
        auto end = client.next_event();
        EXPECT_TRUE(end && end->message_end());
        if (!end || !end->message_end()) {
            continue;
        }
        auto owned_trailers = std::move(*end->message_end()).take_trailers();
        EXPECT_EQ(owned_trailers.size(), std::size_t{1});
        EXPECT_TRUE(owned_trailers.front().name() == trailer_name);
        EXPECT_TRUE(owned_trailers.front().value() == trailer_value);

        head.resize(field_offset);
        head.push_back(static_cast<char>(0xbf));
        trailer.assign(1, static_cast<char>(0xbe));
        wire.clear();
        append_header_section(wire, 3, head, false, fragmented);
        append_header_section(wire, 3, trailer, true, fragmented);
        EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
        std::fill(wire.begin(), wire.end(), '#');
        auto indexed_response = client.next_event();
        EXPECT_TRUE(indexed_response && indexed_response->response_head());
        if (indexed_response && indexed_response->response_head()) {
            const auto& indexed_head = indexed_response->response_head()->head();
            EXPECT_EQ(indexed_head.headers().size(), std::size_t{1});
            EXPECT_TRUE(indexed_head.headers().front().name() == head_name);
            EXPECT_TRUE(indexed_head.headers().front().value() == head_value);
        }
        auto indexed_end = client.next_event();
        EXPECT_TRUE(indexed_end && indexed_end->message_end());
        if (indexed_end && indexed_end->message_end()) {
            EXPECT_EQ(indexed_end->message_end()->trailers().size(), std::size_t{1});
            EXPECT_TRUE(indexed_end->message_end()->trailers().front().name() == trailer_name);
            EXPECT_TRUE(indexed_end->message_end()->trailers().front().value() == trailer_value);
        }
        EXPECT_TRUE(owned_head.headers().front().value() == head_value);
        EXPECT_TRUE(owned_trailers.front().value() == trailer_value);
    }
}

TEST(Ruvia, http2_public_head_205_keeps_nonzero_content_length_as_metadata) {
    auto client = prepared_client("HEAD");
    std::string block;
    ruvia::test::hpack_encoder::encode_status(block, ruvia::http_status::reset_content);
    ruvia::test::hpack_encoder::encode_header(block, "content-length", "7");
    auto wire = settings_frame();
    append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 1, block);
    EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
    const auto head = client.next_event();
    EXPECT_TRUE(head && head->response_head());
    if (head && head->response_head()) {
        const auto& received = head->response_head()->head();
        EXPECT_TRUE(received.status() == ruvia::http_status::reset_content);
        EXPECT_TRUE(!received.headers().empty());
        if (!received.headers().empty()) {
            EXPECT_EQ(received.headers().front().value(), "7");
        }
    }
    const auto end = client.next_event();
    EXPECT_TRUE(end && end->message_end());
    if (end && end->message_end()) {
        EXPECT_TRUE(end->message_end()->content_semantics() == ruvia::http_message_content_semantics::metadata_only);
    }
    EXPECT_TRUE(!client.next_event());
    EXPECT_TRUE(!client.connection_error());
}

TEST(Ruvia, http2_public_205_content_is_discarded_with_flow_control_credit_returned) {
    // RFC 9110 section 15.3.6 binds only the 205 sender; DATA framing is
    // unambiguous, so the client consumes and discards content.
    for (const bool declared : {false, true}) {
        auto client = prepared_client();
        std::string block;
        ruvia::test::hpack_encoder::encode_status(block, ruvia::http_status::reset_content);
        // Enough discarded bytes to cross the half-window WINDOW_UPDATE threshold.
        const std::string bulk(16384, 'e');
        constexpr int bulk_frames = 33;
        if (declared) {
            ruvia::test::hpack_encoder::encode_header(block, "content-length", std::to_string(bulk.size() * bulk_frames));
        }
        auto wire = settings_frame();
        // Acknowledged SETTINGS put the advertised 1 MiB stream window in force.
        append_frame(wire, ruvia::http2_frame_type::settings, 0x1, 0, {});
        append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 1, block);
        for (int frame = 0; frame != bulk_frames; ++frame) {
            append_frame(wire, ruvia::http2_frame_type::data, frame + 1 == bulk_frames ? 0x1 : 0x0, 1, bulk);
        }
        EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
        const auto head = client.next_event();
        EXPECT_TRUE(head && head->response_head() && head->response_head()->head().status() == ruvia::http_status::reset_content);
        const auto end = client.next_event();
        EXPECT_TRUE(end && end->message_end());
        EXPECT_TRUE(!client.next_event());
        EXPECT_TRUE(!client.connection_error());
        // The discarded bytes' connection credit is returned without an owner.
        constexpr std::string_view connection_window_update{"\0\0\x04\x08\0\0\0\0\0", 9};
        const auto output = ruvia::test::drain_output(client);
        EXPECT_TRUE(std::string_view(output).find(connection_window_update) != std::string_view::npos);
    }

    // Content-Length still binds the DATA sum (RFC 9113 section 8.1.1).
    auto client = prepared_client();
    std::string block;
    ruvia::test::hpack_encoder::encode_status(block, ruvia::http_status::reset_content);
    ruvia::test::hpack_encoder::encode_header(block, "content-length", "2");
    auto wire = settings_frame();
    append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 1, block);
    append_frame(wire, ruvia::http2_frame_type::data, 0x1, 1, "hello");
    EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
    const auto head = client.next_event();
    EXPECT_TRUE(head && head->response_head());
    while (auto event = client.next_event()) {
        EXPECT_TRUE(!event->data());
        EXPECT_TRUE(!event->message_end());
    }
    EXPECT_TRUE(!client.connection_error());
}

TEST(Ruvia, http2_public_message_end_reports_metadata_only_and_empty_trailers) {
    for (const auto method : {std::string_view("HEAD"), std::string_view("GET")}) {
        auto client = prepared_client(method);
        auto wire = settings_frame();
        append_response(wire, 1, method == "HEAD" ? "200" : "304");
        EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
        auto head = client.next_event();
        EXPECT_TRUE(head && head->response_head() != nullptr);
        auto end = client.next_event();
        EXPECT_TRUE(end && end->message_end() != nullptr);
        EXPECT_TRUE(end->message_end()->trailers().empty());
        EXPECT_TRUE(end->message_end()->content_semantics() == ruvia::http_message_content_semantics::metadata_only);
    }
    auto client = prepared_client();
    auto wire = settings_frame();
    append_response(wire, 1, "200", "body");
    EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
    EXPECT_TRUE(client.next_event().has_value());
    EXPECT_TRUE(client.next_event().has_value());
    const auto end = client.next_event();
    EXPECT_TRUE(end && end->message_end() != nullptr);
    EXPECT_TRUE(end->message_end()->content_semantics() == ruvia::http_message_content_semantics::content);
}

// nghttp2 offers no rollback once input processing allocates, so an allocation
// Errors nghttp2 reports as fatal from its receive call still end the connection
// with a GOAWAY carrying the mapped error code.
TEST(Ruvia, http2_public_fatal_receive_errors_end_in_goaway) {
    const auto goaway_error = [](std::string_view output) -> std::optional<std::uint32_t> {
        if (const auto frame = next_goaway(output)) {
            return frame->error_code_;
        }
        return std::nullopt;
    };
    {
        auto server = server_without_preface();
        EXPECT_TRUE(server.feed("GET / HTTP/1.1\r\nHost: example.test\r\n\r\n") == ruvia::http2_feed_status::protocol_failure);
        EXPECT_TRUE(server.connection_error() == ruvia::http2_error_code::protocol_error);
        EXPECT_TRUE(goaway_error(ruvia::test::drain_output(server)) == static_cast<std::uint32_t>(ruvia::http2_error_code::protocol_error));
    }
    {
        // CVE-2024-27316: a header block may not continue indefinitely.
        auto server = started_server();
        std::string wire;
        append_frame(wire, ruvia::http2_frame_type::headers, 0, 1, {});
        for (std::size_t index = 0; index != 1025; ++index) {
            append_frame(wire, ruvia::http2_frame_type::continuation, 0, 1, {});
        }
        EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::protocol_failure);
        EXPECT_TRUE(server.connection_error() == ruvia::http2_error_code::enhance_your_calm);
        EXPECT_TRUE(goaway_error(ruvia::test::drain_output(server)) == static_cast<std::uint32_t>(ruvia::http2_error_code::enhance_your_calm));
    }
}

TEST(Ruvia, http2_public_data_credit_merge_is_linear) {
    auto client = prepared_client();
    auto wire = client_response_wire("x", false, false);
    append_frame(wire, ruvia::http2_frame_type::data, 0x1, 1, "x");
    EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
    std::string drained;
    ruvia::test::drain_output(client, drained);
    EXPECT_TRUE(client.next_event().has_value());
    auto first = client.next_event();
    EXPECT_TRUE(first && first->data() != nullptr);
    auto first_credit = std::move(*first->data()).take_credit();
    constexpr std::size_t frame_count = 2;
    for (std::size_t index = 1; index < frame_count; ++index) {
        auto chunk = client.next_event();
        EXPECT_TRUE(chunk && chunk->data() != nullptr);
        auto next_credit = std::move(*chunk->data()).take_credit();
        first_credit.merge(std::move(next_credit));
        EXPECT_TRUE(first_credit.valid());
        EXPECT_TRUE(!next_credit.valid());
        EXPECT_TRUE(!client.wants_write());
    }
    auto end = client.next_event();
    EXPECT_TRUE(end && end->message_end() != nullptr);
    EXPECT_TRUE(!client.wants_write());
    (void)ruvia::http_received_data_credit(std::move(first_credit));
    EXPECT_TRUE(client.submit_reset(1, ruvia::http2_error_code::cancel) == ruvia::http_submit_status::closed);
}

TEST(Ruvia, http2_public_data_credit_merge_rejects_different_connection_unchanged) {
    auto first_client = prepared_client();
    auto first_wire = settings_frame();
    append_response(first_wire, 1, "200", "a", {}, {});
    EXPECT_TRUE(first_client.feed(first_wire) == ruvia::http2_feed_status::accepted);
    (void)first_client.next_event();
    auto first_event = first_client.next_event();
    auto first_credit = std::move(*first_event->data()).take_credit();

    auto second_client = prepared_client();
    auto second_wire = settings_frame();
    append_response(second_wire, 1, "200", "b", {}, {});
    EXPECT_TRUE(second_client.feed(second_wire) == ruvia::http2_feed_status::accepted);
    (void)second_client.next_event();
    auto second_event = second_client.next_event();
    auto second_credit = std::move(*second_event->data()).take_credit();

    EXPECT_TRUE(ruvia::test::throws_on([&] {
        (void)first_credit.merge(std::move(second_credit));
    }));
    EXPECT_TRUE(first_credit.valid());
    EXPECT_TRUE(second_credit.valid());
    (void)ruvia::http_received_data_credit(std::move(first_credit));
    (void)ruvia::http_received_data_credit(std::move(second_credit));
    EXPECT_TRUE(!first_client.connection_error());
    EXPECT_TRUE(!second_client.connection_error());
}

TEST(Ruvia, http2_public_data_credit_merge_rejects_different_stream_unchanged) {
    auto client = prepared_client();
    const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/two"});
    EXPECT_TRUE(submitted.has_value());

    auto wire = settings_frame();
    append_response(wire, 1, "200", "a");
    append_response(wire, 3, "200", "b");
    EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
    (void)client.next_event();
    auto first_event = client.next_event();
    EXPECT_TRUE(first_event && first_event->data() != nullptr);
    auto first_credit = std::move(*first_event->data()).take_credit();
    (void)client.next_event();
    (void)client.next_event();
    auto second_event = client.next_event();
    EXPECT_TRUE(second_event && second_event->data() != nullptr);
    auto second_credit = std::move(*second_event->data()).take_credit();

    EXPECT_TRUE(ruvia::test::throws_on([&] {
        first_credit.merge(std::move(second_credit));
    }));
    EXPECT_TRUE(first_credit.valid());
    EXPECT_TRUE(second_credit.valid());
    (void)ruvia::http_received_data_credit(std::move(first_credit));
    (void)ruvia::http_received_data_credit(std::move(second_credit));
    EXPECT_TRUE(!client.connection_error());
}

TEST(Ruvia, http2_public_request_headers_remain_valid_while_trailers_arrive) {
    auto server = ruvia::http2_connection::server({});
    const std::string initial_value(700, 'a');
    const std::string trailer_value(3000, 'b');
    auto block = request_block("POST", "/");
    ruvia::test::hpack_encoder::encode_header(block, "x-initial", initial_value);
    auto wire = client_preface();
    append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 1, block);
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
    auto request = server.next_event();
    EXPECT_TRUE(request && request->request_head() != nullptr);
    const auto built_initial = request->request_head()->build_request();
    const auto borrowed = built_initial.header("x-initial");
    EXPECT_TRUE(borrowed && *borrowed == initial_value);

    block.clear();
    ruvia::test::hpack_encoder::encode_header(block, "x-trailer", trailer_value);
    std::string trailers;
    append_frame(trailers, ruvia::http2_frame_type::headers, 0x5, 1, block);
    EXPECT_TRUE(server.feed(trailers) == ruvia::http2_feed_status::accepted);
    auto end = server.next_event();
    EXPECT_TRUE(end && end->message_end() != nullptr);
    EXPECT_TRUE(borrowed && *borrowed == initial_value);
    const auto built_after = request->request_head()->build_request();
    EXPECT_TRUE(!built_after.header("x-trailer"));
    const auto fields_value = end->message_end()->trailers();
    EXPECT_TRUE(fields_value.size() == 1);
    if (!fields_value.empty()) {
        EXPECT_TRUE(fields_value.front().value() == trailer_value);
    }
}

// A trailer declaration never authorizes forbidden actual trailers. Fields the
// sender was not permitted to generate (RFC 9110 section 6.5.1) are discarded
// and never merged into the head; connection-specific fields stay malformed
// (RFC 9113 section 8.2.2).
TEST(Ruvia, http2_public_trailer_declaration_does_not_authorize_forbidden_actual_fields) {
    for (const std::string_view forbidden : {"content-length", "host", "cache-control", "connection"}) {
        const bool malformed = forbidden == "connection";
        auto wire = client_preface();
        auto block = request_block("POST", "/");
        ruvia::test::hpack_encoder::encode_header(block, "content-length", "3");
        ruvia::test::hpack_encoder::encode_header(block, "trailer", "Content-Length, Host, bad field");
        append_header_section(wire, 1, block, false, true);
        append_frame(wire, ruvia::http2_frame_type::data, 0, 1, "abc");
        block.clear();
        ruvia::test::hpack_encoder::encode_header(block, "x-checksum", "kept");
        ruvia::test::hpack_encoder::encode_header(block, forbidden, forbidden == "host" ? "other.test" : "99");
        append_header_section(wire, 1, block, true, true);
        block.clear();
        append_request_fields(block, "GET", "/next");
        append_header_section(wire, 3, block, true, false);
        auto server = ruvia::http2_connection::server({});
        EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
        std::optional<ruvia::http_stream_request_head_event> first;
        std::optional<ruvia::http_stream_request_head_event> next;
        std::string body;
        unsigned resets = 0;
        unsigned first_ends = 0;
        unsigned next_ends = 0;
        std::size_t first_trailers = 0;
        bool kept_checksum = false;
        while (auto event = server.next_event()) {
            if (auto* head = event->request_head()) {
                if (head->stream_id() == 1) {
                    first.emplace(std::move(*head));
                } else if (head->stream_id() == 3) {
                    next.emplace(std::move(*head));
                }
            } else if (auto* chunk = event->data()) {
                EXPECT_TRUE(chunk->stream_id() == 1);
                body.append(chunk->text());
                (void)std::move(*chunk).take_credit();
            } else if (const auto* end = event->message_end()) {
                if (end->stream_id() == 1) {
                    ++first_ends;
                    first_trailers = end->trailers().size();
                    kept_checksum = first_trailers != 0 && end->trailers().front().name() == "x-checksum" && end->trailers().front().value() == "kept";
                }
                next_ends += end->stream_id() == 3;
            } else if (const auto* closed = event->stream_closed()) {
                resets += closed->stream_id() == 1 && closed->try_http2_error() == ruvia::http2_error_code::protocol_error;
            }
        }
        EXPECT_TRUE(first && next && next_ends == 1);
        EXPECT_EQ(resets, malformed ? 1U : 0U);
        EXPECT_EQ(first_ends, malformed ? 0U : 1U);
        if (!malformed) {
            EXPECT_EQ(first_trailers, std::size_t{1});
            EXPECT_TRUE(kept_checksum);
        }
        EXPECT_EQ(body, "abc");
        EXPECT_TRUE(!server.connection_error());
        if (first) {
            const auto built_first = first->build_request();
            EXPECT_EQ(built_first.header("Trailer").value_or(""), "Content-Length, Host, bad field");
            EXPECT_EQ(built_first.header("Content-Length").value_or(""), "3");
            EXPECT_EQ(built_first.header("Host").value_or(""), "example.test");
        }
        if (next) {
            EXPECT_EQ(next->request_view().path_, "/next");
            ruvia::http_response reply;
            EXPECT_TRUE(submit_buffered_response(server, 3, reply) == ruvia::http_submit_status::accepted);
        }
    }
}

TEST(RuviaHttpPublicApi, http2_fingerprint_collector_formats_settings_window_priority_and_pseudo_order) {
    using phase = ruvia::http2_header_observation_phase;
    ruvia::http2_fingerprint_collector collector;
    collector.observe_frame({
        .type_ = ruvia::http2_frame_type::settings,
        .settings_ = {{
            {ruvia::http2_setting_id::header_table_size, 65536},
            {ruvia::http2_setting_id::enable_push, 0},
            {ruvia::http2_setting_id::initial_window_size, 6291456},
            {ruvia::http2_setting_id::max_header_list_size, 262144},
        }},
        .settings_count_ = 4,
    });
    collector.observe_frame({.type_ = ruvia::http2_frame_type::window_update, .window_increment_ = 15663105});
    collector.observe_frame({.stream_id_ = 3, .type_ = ruvia::http2_frame_type::priority, .priority_ = ruvia::http2_received_priority{.stream_id_ = 3, .weight_ = 201}});

    collector.observe_header({.stream_id_ = 1, .phase_ = phase::begin});
    for (const std::string_view pseudo : {":method", ":authority", ":scheme", ":path", ":protocol"}) {
        collector.observe_header({.stream_id_ = 1, .phase_ = phase::field, .name_ = pseudo, .value_ = "x"});
    }
    collector.observe_header({.stream_id_ = 1, .phase_ = phase::field, .name_ = "user-agent", .value_ = "Ruvia"});
    collector.observe_header({.stream_id_ = 1, .phase_ = phase::end});

    EXPECT_TRUE(collector.complete());
    EXPECT_FALSE(collector.failed());
    EXPECT_EQ(collector.fingerprint(), "1:65536;2:0;4:6291456;6:262144|15663105|3:0:0:201|m,a,s,p,p");
}

TEST(Ruvia, http2_fingerprint_collector_enforces_remaining_byte_budget_without_underflow) {
    ruvia::http2_fingerprint_collector collector({.max_frames_ = 32, .max_bytes_ = 16});
    // The first frame leaves three bytes, less than another frame header.
    collector.observe_frame({.payload_length_ = 4, .type_ = ruvia::http2_frame_type::window_update, .window_increment_ = 1});
    ASSERT_FALSE(collector.failed());
    collector.observe_frame({.type_ = ruvia::http2_frame_type::window_update, .window_increment_ = 1});
    EXPECT_TRUE(collector.failed());
}

TEST(Ruvia, http2_connection_exposes_native_memory_budget_and_drops_stream_head_storage) {
    EXPECT_THROW((void)ruvia::http2_connection::server({.max_native_memory_bytes_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http2_connection::server({.max_native_memory_bytes_ = 64}), std::bad_alloc);

    ruvia::test::output_relay relay;
    auto client = ruvia::http2_connection::client({});
    auto server = ruvia::http2_connection::server({});
    const auto baseline_live = server.live_native_memory_bytes();
    EXPECT_GT(baseline_live, 0U);
    relay.transfer(client, server);
    relay.transfer(server, client);
    relay.transfer(client, server);

    const std::string big_value(2048, 'k');
    const std::string cookie_value = "sid=" + std::string(1024, 'c');
    const std::array headers{
        ruvia::http_header_view{"content-type", "application/octet-stream"},
        ruvia::http_header_view{"x-large-a", big_value},
        ruvia::http_header_view{"cookie", cookie_value},
    };
    const auto stream_id = client.submit_request_head({
        .method_ = "POST",
        .scheme_ = "https",
        .authority_ = "example.test",
        .target_ = "/stream",
        .headers_ = headers,
        .content_ = ruvia::http_request_content_plan::streaming(5),
    });
    ASSERT_TRUE(stream_id.has_value());
    relay.transfer(client, server);

    auto head = take_request_head(server);
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(head->declared_content_length(), std::optional<std::uint64_t>{5});
    const auto built = head->build_request();
    EXPECT_EQ(built.header("x-large-a"), std::optional<std::string_view>{big_value});
    head.reset();

    // Stream remains open cleanly for body and response even after caller drops head event.
    EXPECT_EQ(client.submit_data(*stream_id, "hello", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
    relay.transfer(client, server);
    std::string body;
    bool ended = false;
    while (auto event = server.next_event()) {
        if (auto* data = event->data()) {
            body.append(data->text());
            (void)std::move(*data).take_credit();
        } else if (event->message_end()) {
            ended = true;
        }
    }
    EXPECT_EQ(body, "hello");
    EXPECT_TRUE(ended);
    ruvia::http_response response;
    response.status(ruvia::http_status::no_content);
    EXPECT_TRUE(server.submit_response_head(*stream_id, response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::post, response)).has_value());
    EXPECT_GE(server.live_native_memory_bytes(), baseline_live);
}

TEST(Ruvia, http2_header_fragment_budget_yields_to_frame_size_and_frame_sequence_errors) {
    // With 4 * max_header_list_size_ (4096) < max_frame_size_ (16384), structural
    // frame errors must still report RFC 9113 FRAME_SIZE_ERROR / PROTOCOL_ERROR
    // rather than COMPRESSION_ERROR.
    {
        auto server = ruvia::http2_connection::server({.max_header_list_size_ = 1024});
        auto wire = client_preface();
        append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 1, std::string(16385, '\0'));
        EXPECT_EQ(server.feed(wire), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::frame_size_error);
    }
    {
        auto server = ruvia::http2_connection::server({.max_header_list_size_ = 1024});
        auto wire = client_preface();
        append_frame(wire, ruvia::http2_frame_type::continuation, 0x4, 1, std::string(5000, '\0'));
        EXPECT_EQ(server.feed(wire), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::protocol_error);
    }
    {
        auto server = ruvia::http2_connection::server({.max_header_list_size_ = 1024});
        auto wire = client_preface();
        append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 0, std::string(5000, '\0'));
        EXPECT_EQ(server.feed(wire), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::protocol_error);
    }
    {
        auto server = ruvia::http2_connection::server({.max_header_list_size_ = 1024});
        auto wire = client_preface();
        std::string partial;
        ruvia::test::hpack_encoder::encode_header(partial, ":method", "GET");
        append_frame(wire, ruvia::http2_frame_type::headers, 0x0, 1, partial);
        append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 3, std::string(5000, '\0'));
        EXPECT_EQ(server.feed(wire), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::protocol_error);
    }
}

TEST(Ruvia, http2_escaped_received_data_credit_outlives_connection_and_codec_memory_without_uaf) {
    std::optional<ruvia::http_received_data_credit> escaped_credit;
    {
        struct memory_probe final {
            std::size_t live_bytes_{0};
            bool alive_{true};
            ~memory_probe() {
                alive_ = false;
            }
            static void* alloc(std::size_t bytes, std::size_t alignment, void* ctx) {
                auto& self = *static_cast<memory_probe*>(ctx);
                if (!self.alive_) {
                    std::terminate();
                }
                void* ptr = ::operator new(bytes, std::align_val_t{alignment});
                self.live_bytes_ += bytes;
                return ptr;
            }
            static void dealloc(void* ptr, std::size_t bytes, std::size_t alignment, void* ctx) noexcept {
                auto& self = *static_cast<memory_probe*>(ctx);
                if (!self.alive_) {
                    std::terminate();
                }
                self.live_bytes_ -= bytes;
                ::operator delete(ptr, bytes, std::align_val_t{alignment});
            }
        } probe;

        {
            ruvia::http_codec_memory codec_memory(4 * 1024 * 1024, {&probe, &memory_probe::alloc, &memory_probe::dealloc});
            {
                ruvia::test::output_relay relay;
                auto client = ruvia::http2_connection::client({});
                auto server = ruvia::http2_connection::server({.memory_ = &codec_memory});
                EXPECT_GT(codec_memory.live_bytes(), 0U);
                relay.transfer(client, server);
                relay.transfer(server, client);
                relay.transfer(client, server);

                const std::array headers{ruvia::http_header_view{"content-type", "text/plain"}};
                const auto stream_id = client.submit_request_head({
                    .method_ = "POST",
                    .scheme_ = "https",
                    .authority_ = "example.test",
                    .target_ = "/credit-escape",
                    .headers_ = headers,
                    .content_ = ruvia::http_request_content_plan::streaming(11),
                });
                ASSERT_TRUE(stream_id.has_value());
                ASSERT_EQ(client.submit_data(*stream_id, "escaped-pay", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
                relay.transfer(client, server);

                while (auto event = server.next_event()) {
                    if (auto* data = event->data()) {
                        escaped_credit.emplace(std::move(*data).take_credit());
                    }
                }
                ASSERT_TRUE(escaped_credit.has_value());
                EXPECT_TRUE(escaped_credit->valid());
            }
            // Destroying http2_connection immediately destroys http2_engine and releases
            // all native nghttp2 allocations even while escaped_credit remains live.
            EXPECT_EQ(codec_memory.live_bytes(), 0U);
            EXPECT_EQ(probe.live_bytes_, 0U);
        }
    }
    // Both http2_connection and http_codec_memory (and its callback context) are gone.
    ASSERT_TRUE(escaped_credit.has_value());
    EXPECT_TRUE(escaped_credit->valid());
    escaped_credit.reset();
}

TEST(Ruvia, http2_stream_window_update_and_received_trailers_filtering) {
    ruvia::test::output_relay relay;
    auto client = ruvia::http2_connection::client({});
    auto server = ruvia::http2_connection::server({});
    relay.transfer(client, server);
    relay.transfer(server, client);
    relay.transfer(client, server);

    const std::array headers{ruvia::http_header_view{"content-type", "text/plain"}};
    const auto stream_id = client.submit_request_head({
        .method_ = "POST",
        .scheme_ = "https",
        .authority_ = "example.test",
        .target_ = "/progress",
        .headers_ = headers,
        .content_ = ruvia::http_request_content_plan::streaming(),
    });
    ASSERT_TRUE(stream_id.has_value());
    relay.transfer(client, server);
    while (server.next_event().has_value()) {
    }

    const auto window_before = server.send_window_state(*stream_id);
    ASSERT_TRUE(window_before.has_value());

    // Stream-specific WINDOW_UPDATE increases only that stream's send window.
    std::string window_wire;
    append_frame(window_wire, ruvia::http2_frame_type::window_update, 0, *stream_id, u32_bytes(1024));
    ASSERT_EQ(server.feed(window_wire), ruvia::http2_feed_status::accepted);
    const auto window_after = server.send_window_state(*stream_id);
    ASSERT_TRUE(window_after.has_value());
    EXPECT_EQ(window_after->connection_window_, window_before->connection_window_);
    EXPECT_EQ(window_after->stream_window_, window_before->stream_window_ + 1024);

    // Received trailers retain permitted fields and discard prohibited fields.
    std::string trailer_block;
    ruvia::test::hpack_encoder::encode_header(trailer_block, "x-checksum", "abc123");
    ruvia::test::hpack_encoder::encode_header(trailer_block, "content-length", "0");
    std::string trailer_wire;
    append_frame(trailer_wire, ruvia::http2_frame_type::headers, 0x5, *stream_id, trailer_block);
    ASSERT_EQ(server.feed(trailer_wire), ruvia::http2_feed_status::accepted);

    bool adopted = false;
    while (auto event = server.next_event()) {
        if (auto* end = event->message_end()) {
            ruvia::http_request_trailers trailers;
            EXPECT_EQ(trailers.append_received(std::move(*end).take_trailers()), ruvia::http_request_trailer_status::accepted);
            EXPECT_EQ(trailers.field("x-checksum"), std::optional<std::string_view>{"abc123"});
            EXPECT_FALSE(trailers.field("content-length").has_value());
            adopted = true;
        }
    }
    EXPECT_TRUE(adopted);
}

TEST(Ruvia, http2_rapid_reset_cannot_bank_unlimited_credits_from_completed_responses) {
    ruvia::test::output_relay relay;
    auto client = ruvia::http2_connection::client({});
    auto server = ruvia::http2_connection::server({});
    relay.transfer(client, server);
    relay.transfer(server, client);
    relay.transfer(client, server);

    // Complete 10 normal exchanges first; debt stays clamped at 0 and must not
    // accumulate banked reset credit beyond the burst ceiling (256).
    for (int i = 0; i < 10; ++i) {
        const auto id = client.submit_request_head({.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/ok"});
        ASSERT_TRUE(id.has_value());
        relay.transfer(client, server);
        while (server.next_event().has_value()) {
        }
        ruvia::http_response resp;
        ASSERT_TRUE(server.submit_streaming_response_head(*id, std::move(resp)).has_value());
        ASSERT_EQ(server.submit_data(*id, "ok", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
        relay.transfer(server, client);
        while (client.next_event().has_value()) {
        }
    }

    // Now send max_unprocessed_stream_resets + 1 consecutive HEADERS + RST_STREAM
    // bursts without letting any response complete; must trip ENHANCE_YOUR_CALM
    // right at the ceiling rather than banking credit from the 10 earlier responses.
    bool tripped = false;
    for (std::uint32_t i = 0; i <= ruvia::max_unprocessed_stream_resets; ++i) {
        const auto id = client.submit_request_head({.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/rst"});
        ASSERT_TRUE(id.has_value());
        ASSERT_EQ(client.submit_reset(*id, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
        const auto status = relay.feed(client, server);
        while (server.next_event().has_value()) {
        }
        if (status != ruvia::http2_feed_status::accepted) {
            EXPECT_EQ(i, ruvia::max_unprocessed_stream_resets);
            EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::enhance_your_calm);
            tripped = true;
            break;
        }
    }
    EXPECT_TRUE(tripped);
}
