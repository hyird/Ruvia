#include "ruvia/http2_connection.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <new>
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
using ruvia::test::http2::connected_peers;
using ruvia::test::http2::prepared_client;
using ruvia::test::http2::request_block;
using ruvia::test::http2::server_request_wire;
using ruvia::test::http2::server_without_preface;
using ruvia::test::http2::setting_payload;
using ruvia::test::http2::settings_frame;
using ruvia::test::http2::submit_buffered_response;
using ruvia::test::http2::u32_bytes;

template <typename head_type, typename body_type>
constexpr bool can_build_http2_request = requires(head_type&& head, body_type&& body) { std::forward<head_type>(head).build_request(std::forward<body_type>(body)); };

static_assert(can_build_http2_request<ruvia::http_stream_request_head_event&, std::string&>);
static_assert(can_build_http2_request<const ruvia::http_stream_request_head_event&, const std::string&>);
static_assert(can_build_http2_request<ruvia::http_stream_request_head_event&, std::string_view>);
static_assert(can_build_http2_request<ruvia::http_stream_request_head_event&, const char (&)[5]>);
static_assert(!can_build_http2_request<ruvia::http_stream_request_head_event&, std::string>);
static_assert(!can_build_http2_request<ruvia::http_stream_request_head_event&, const std::string>);
static_assert(!can_build_http2_request<ruvia::http_stream_request_head_event, std::string_view>);
static_assert(!can_build_http2_request<const ruvia::http_stream_request_head_event, std::string_view>);

constexpr std::size_t regular_get_pseudo_field_bytes(std::string_view authority) {
    return 4 * 32 + std::string_view(":methodGET:schemehttps:authority:path/").size() + authority.size();
}

template <std::ranges::input_range range_type>
auto header_field_values(const range_type& fields, std::string_view name) {
    return fields | std::views::filter([name](const auto& field) {
        return field.name() == name;
    }) | std::views::transform([](const auto& field) {
        return field.value();
    });
}

std::string_view single_header_block(ruvia::borrowed_text wire) {
    const auto frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(wire.view()));
    if (!frame || frame->type_ != static_cast<std::uint8_t>(ruvia::http2_frame_type::headers) || (frame->flags_ & 0x2cU) != 0x4U || frame->length_ != wire.size() - ruvia::http2_frame_header_bytes) {
        throw std::logic_error("test expected one complete HTTP/2 header block");
    }
    return wire.view().substr(ruvia::http2_frame_header_bytes);
}
}  // namespace

TEST(Ruvia, http2_public_request_submission_exposes_one_exclusive_success_or_failure_contract) {
    auto client = ruvia::http2_connection::client();
    const auto invalid = client.submit_request_head(ruvia::http_request_head_view{.method_ = "", .authority_ = "example.test"});
    EXPECT_FALSE(invalid.has_value());
    if (!invalid) {
        EXPECT_TRUE(invalid.error() == ruvia::http_submit_status::invalid_message);
    }
    const auto extended = client.submit_request_head(ruvia::http_request_head_view{.method_ = "CONNECT", .protocol_ = "websocket", .authority_ = "example.test"});
    EXPECT_FALSE(extended.has_value());
    if (!extended) {
        EXPECT_TRUE(extended.error() == ruvia::http_submit_status::peer_capability_unavailable);
    }
    const auto regular = client.submit_request_head(ruvia::http_request_head_view{.authority_ = "example.test"});
    EXPECT_TRUE(regular.has_value());
    if (regular) {
        EXPECT_EQ(*regular, std::uint32_t{1});
    }
    const auto connect = client.submit_request_head(ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "example.test:443"});
    EXPECT_TRUE(connect.has_value());
    if (connect) {
        EXPECT_EQ(*connect, std::uint32_t{3});
    }
    auto server = ruvia::http2_connection::server();
    const auto wrong_role = server.submit_request_head(ruvia::http_request_head_view{.authority_ = "example.test"});
    EXPECT_FALSE(wrong_role.has_value());
    if (!wrong_role) {
        EXPECT_TRUE(wrong_role.error() == ruvia::http_submit_status::invalid_state);
    }
}

// RFC 9113 section 8.7: REFUSED_STREAM means the server did not process the
// request, so it is published as unprocessed (retryable), not as a reset stream,
// and the connection stays usable. After a final response head it stays a reset.
TEST(Ruvia, http2_public_client_refused_stream_reports_request_unprocessed) {
    auto client = prepared_client();
    auto wire = settings_frame();
    append_frame(wire, ruvia::http2_frame_type::rst_stream, 0, 1, u32_bytes(static_cast<std::uint32_t>(ruvia::http2_error_code::refused_stream)));
    EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
    bool unprocessed = false;
    while (auto event = client.next_event()) {
        EXPECT_TRUE(event->stream_closed() == nullptr);
        if (const auto* value = event->request_unprocessed()) {
            unprocessed = value->stream_id() == 1;
        }
    }
    EXPECT_TRUE(unprocessed);
    EXPECT_TRUE(!client.connection_error().has_value());
    EXPECT_TRUE(client.submit_request_head(ruvia::http_request_head_view{.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/"}).has_value());

    auto started = prepared_client();
    auto started_wire = client_response_wire("", false, false);
    append_frame(started_wire, ruvia::http2_frame_type::rst_stream, 0, 1, u32_bytes(static_cast<std::uint32_t>(ruvia::http2_error_code::refused_stream)));
    EXPECT_TRUE(started.feed(started_wire) == ruvia::http2_feed_status::accepted);
    bool reset = false;
    while (auto event = started.next_event()) {
        EXPECT_TRUE(event->request_unprocessed() == nullptr);
        if (const auto* closed = event->stream_closed()) {
            reset = closed->try_http2_error() == ruvia::http2_error_code::refused_stream;
        }
    }
    EXPECT_TRUE(reset);
}

TEST(Ruvia, http2_public_server_request_view_hides_stream_storage) {
    auto server = ruvia::http2_connection::server({});
    EXPECT_TRUE(!server.header_block_in_progress());
    (void)ruvia::test::drain_output(server);
    const auto wire = server_request_wire({});
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);

    auto head_event = server.next_event();
    EXPECT_TRUE(head_event && head_event->request_head() != nullptr);
    const auto request_view = head_event->request_head()->request_view();
    EXPECT_TRUE(request_view.method_ == "POST");
    EXPECT_TRUE(request_view.path_ == "/upload");
    const auto window = server.send_window_state(1);
    EXPECT_TRUE(window.has_value());
    EXPECT_TRUE(window->available_ == 65535);
    EXPECT_TRUE(!server.stream_aborted(1));
    EXPECT_TRUE(server.stream_aborted(3));

    auto request = head_event->request_head()->build_request({});
    EXPECT_TRUE(request.method() == "POST");
    const auto handshake = server.validate_websocket_handshake(1, request);
    EXPECT_FALSE(handshake.has_value());
}

// RFC 9113 section 8.2.3: cookie crumbs are joined with "; ". A crumb with an
// empty value is not a cookie-pair and must not leave a leading or trailing
// separator in the joined field value.
TEST(Ruvia, http2_public_server_request_joins_cookie_crumbs_without_empty_members) {
    struct cookie_case final {
        std::array<std::string_view, 3> crumbs_;
        std::optional<std::string_view> expected_;
    };
    const std::array cases{
        cookie_case{{"", "", ""}, std::nullopt},
        cookie_case{{"", "a=b", "c=d"}, "a=b; c=d"},
        cookie_case{{"a=b", "", "c=d"}, "a=b; c=d"},
        cookie_case{{"a=b", "c=d", ""}, "a=b; c=d"},
    };
    for (const auto& test_case : cases) {
        auto server = server_without_preface();
        auto block = request_block("GET", "/");
        for (const auto crumb : test_case.crumbs_) {
            ruvia::test::hpack_encoder::encode_header(block, "cookie", crumb);
        }
        auto wire = client_preface();
        append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 1, block);
        EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
        auto head_event = server.next_event();
        ASSERT_TRUE(head_event && head_event->request_head() != nullptr);
        auto request = head_event->request_head()->build_request({});
        EXPECT_EQ(request.header("cookie"), test_case.expected_);
    }
}

TEST(Ruvia, http2_interleaved_cookies_preserve_host_fallback_and_regular_field_order) {
    auto server = ruvia::http2_connection::server({});
    std::string block;
    ruvia::test::hpack_encoder::encode_header(block, ":method", "GET");
    ruvia::test::hpack_encoder::encode_header(block, ":scheme", "https");
    ruvia::test::hpack_encoder::encode_header(block, ":path", "/items?q=1");
    ruvia::test::hpack_encoder::encode_header(block, "x-tag", "before");
    ruvia::test::hpack_encoder::encode_header(block, "cookie", "a=1");
    ruvia::test::hpack_encoder::encode_header(block, "cookie", "b=2");
    ruvia::test::hpack_encoder::encode_header(block, "host", "example.test");
    const std::string session = "session=" + std::string(256, 'x');
    ruvia::test::hpack_encoder::encode_header(block, "cookie", session);
    ruvia::test::hpack_encoder::encode_header(block, "x-tag", "after");
    ruvia::test::hpack_encoder::encode_header(block, "cookie", "c=3");
    auto wire = client_preface();
    append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 1, block);
    ASSERT_EQ(server.feed(wire), ruvia::http2_feed_status::accepted);
    auto event = server.next_event();
    ASSERT_TRUE(event && event->request_head());
    const auto& head = *event->request_head();
    EXPECT_EQ(head.authority(), "example.test");
    const auto request = head.build_request();
    EXPECT_EQ(request.header("host"), "example.test");
    EXPECT_EQ(request.header("cookie"), "a=1; b=2; " + session + "; c=3");
    const auto headers = request.headers();
    ASSERT_EQ(headers.size(), 4u);
    EXPECT_EQ(headers[0].value(), "before");
    EXPECT_EQ(headers[2].name(), "x-tag");
    EXPECT_EQ(headers[2].value(), "after");
}

TEST(Ruvia, http2_public_server_release_preserves_outstanding_data_credit) {
    auto server = server_without_preface();
    const auto wire = server_request_wire("x");
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);

    auto request = server.next_event();
    auto chunk = server.next_event();
    const auto end = server.next_event();
    auto* request_head = request ? request->request_head() : nullptr;
    auto* body = chunk ? chunk->data() : nullptr;
    EXPECT_TRUE(request_head != nullptr);
    EXPECT_TRUE(body != nullptr && body->text() == "x");
    EXPECT_TRUE(end && end->message_end() != nullptr);
    auto credit = std::move(*body).take_credit();

    ruvia::http_response response;
    EXPECT_TRUE(submit_buffered_response(server, 1, response) == ruvia::http_submit_status::accepted);
    // The outstanding credit keeps the finished stream until it is returned.
    EXPECT_TRUE(server.stream_receive_status(1) == ruvia::http2_stream_receive_status::ended);
    (void)ruvia::http_received_data_credit(std::move(credit));
    EXPECT_TRUE(server.stream_receive_status(1) == ruvia::http2_stream_receive_status::closed);
}

TEST(Ruvia, http2_public_send_window_observation_ends_with_protocol_closure) {
    auto server = ruvia::http2_connection::server({});
    const auto wire = server_request_wire({}, "GET");
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
    auto request = server.next_event();
    auto* head = request ? request->request_head() : nullptr;
    EXPECT_TRUE(head != nullptr);
    if (head == nullptr) {
        return;
    }
    const auto end = server.next_event();
    EXPECT_TRUE(end && end->message_end());
    EXPECT_TRUE(!server.next_event());
    EXPECT_TRUE(server.send_window_state(1).has_value());

    ruvia::http_response response;
    EXPECT_TRUE(submit_buffered_response(server, 1, response) == ruvia::http_submit_status::accepted);
    EXPECT_TRUE(head->request_view().method_ == "GET");
    EXPECT_TRUE(!server.send_window_state(1));
    EXPECT_EQ(server.pending_data_output_bytes(1), std::size_t{0});
    EXPECT_TRUE(!server.send_window_state(1));
}

// RFC 9113 section 5.1 (closed): WINDOW_UPDATE frames received on a closed
// stream are ignored, including a zero increment.
TEST(Ruvia, http2_public_window_update_on_closed_stream_is_ignored) {
    auto server = server_without_preface();
    const auto request_wire = server_request_wire({}, "GET");
    EXPECT_TRUE(server.feed(request_wire) == ruvia::http2_feed_status::accepted);
    auto request = server.next_event();
    auto* head = request ? request->request_head() : nullptr;
    EXPECT_TRUE(head != nullptr);
    if (head == nullptr) {
        return;
    }
    (void)server.next_event();
    ruvia::http_response response;
    EXPECT_TRUE(submit_buffered_response(server, 1, response) == ruvia::http_submit_status::accepted);
    (void)ruvia::test::drain_output(server);

    std::string wire;
    append_frame(wire, ruvia::http2_frame_type::window_update, 0, 1, std::string_view("\x00\x00\x00\x00", 4));
    append_frame(wire, ruvia::http2_frame_type::window_update, 0, 1, std::string_view("\x00\x00\x01\x00", 4));
    // A later request proves the connection stayed usable.
    const auto block = request_block("GET", "/next");
    append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 3, block);
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
    EXPECT_TRUE(!server.connection_error().has_value());
    EXPECT_TRUE(!server.wants_write());
    auto next = server.next_event();
    EXPECT_TRUE(next && next->request_head() && next->request_head()->stream_id() == 3);
    EXPECT_EQ(head->request_view().method_, "GET");
}

TEST(Ruvia, http2_public_send_window_observation_excludes_reset_streams_with_credit) {
    for (const bool peer_reset : {false, true}) {
        auto server = ruvia::http2_connection::server({});
        auto wire = server_request_wire("x", "POST", {}, false);
        EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
        auto request = server.next_event();
        auto* head = request ? request->request_head() : nullptr;
        auto chunk = server.next_event();
        auto* body = chunk ? chunk->data() : nullptr;
        EXPECT_TRUE(head != nullptr && body != nullptr);
        if (head == nullptr || body == nullptr) {
            continue;
        }
        auto credit = std::move(*body).take_credit();
        chunk.reset();
        EXPECT_TRUE(!server.next_event());

        wire.clear();
        append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, setting_payload(ruvia::http2_setting_id::initial_window_size, 0));
        EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
        ruvia::http_response response;
        EXPECT_TRUE(server.submit_streaming_response_head(1, std::move(response)).has_value());
        const auto blocked = server.submit_data(1, "blocked", ruvia::http_stream_end::keep_open, 7);
        EXPECT_TRUE(blocked.status_ == ruvia::http_data_submit_status::backpressured);
        EXPECT_EQ(blocked.consumed_bytes_, std::size_t{0});
        EXPECT_TRUE(server.send_window_state(1).has_value());
        EXPECT_EQ(server.pending_data_output_bytes(1), std::size_t{0});

        if (peer_reset) {
            constexpr std::array<char, 4> cancel{0, 0, 0, 8};
            wire.clear();
            append_frame(wire, ruvia::http2_frame_type::rst_stream, 0, 1, std::string_view(cancel.data(), cancel.size()));
            EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
            const auto closed = server.next_event();
            EXPECT_TRUE(closed && closed->stream_closed());
            EXPECT_TRUE(!server.next_event());
        } else {
            EXPECT_TRUE(server.submit_reset(1, ruvia::http2_error_code::cancel) == ruvia::http_submit_status::accepted);
        }

        EXPECT_TRUE(credit.valid());
        EXPECT_TRUE(head->request_view().method_ == "POST");
        EXPECT_TRUE(!server.send_window_state(1));
        EXPECT_TRUE(server.stream_aborted(1));
        const auto retry = server.submit_data(1, "blocked", ruvia::http_stream_end::keep_open, 7);
        EXPECT_TRUE(retry.status_ == ruvia::http_data_submit_status::closed);
        EXPECT_EQ(retry.consumed_bytes_, std::size_t{0});
        EXPECT_EQ(server.pending_data_output_bytes(1), std::size_t{0});
        EXPECT_TRUE(!server.send_window_state(1));
        (void)ruvia::http_received_data_credit(std::move(credit));
        EXPECT_TRUE(!server.send_window_state(1));
    }
}

TEST(Ruvia, http2_public_send_window_observation_keeps_unconsumed_half_closed_streams) {
    auto server = ruvia::http2_connection::server({});
    auto wire = server_request_wire({}, "GET");
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
    auto request = server.next_event();
    auto* head = request ? request->request_head() : nullptr;
    EXPECT_TRUE(head != nullptr);
    if (head == nullptr) {
        return;
    }
    const auto end = server.next_event();
    EXPECT_TRUE(end && end->message_end());
    EXPECT_TRUE(!server.next_event());
    EXPECT_TRUE(server.stream_receive_status(1) == ruvia::http2_stream_receive_status::ended);

    wire.clear();
    append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, setting_payload(ruvia::http2_setting_id::initial_window_size, 0));
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
    ruvia::http_response response;
    EXPECT_TRUE(server.submit_streaming_response_head(1, std::move(response)).has_value());
    (void)ruvia::test::drain_output(server);
    const auto blocked = server.submit_data(1, "body", ruvia::http_stream_end::end_stream, 4);
    EXPECT_TRUE(blocked.status_ == ruvia::http_data_submit_status::backpressured);
    EXPECT_EQ(blocked.consumed_bytes_, std::size_t{0});
    const auto window = server.send_window_state(1);
    EXPECT_TRUE(window.has_value());
    if (window) {
        EXPECT_EQ(window->stream_window_, 0);
        EXPECT_EQ(window->available_, std::uint32_t{0});
    }
    EXPECT_EQ(server.pending_data_output_bytes(1), std::size_t{0});

    wire.clear();
    append_frame(wire, ruvia::http2_frame_type::window_update, 0, 1, u32_bytes(4));
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
    EXPECT_TRUE(!server.wants_write());
    EXPECT_TRUE(server.send_window_state(1)->available_ == 4);
    const auto retried = server.submit_data(1, "body", ruvia::http_stream_end::end_stream, 4);
    EXPECT_TRUE(retried.status_ == ruvia::http_data_submit_status::complete);
    EXPECT_EQ(retried.consumed_bytes_, std::size_t{4});
    EXPECT_TRUE(!server.send_window_state(1));
    EXPECT_EQ(server.pending_data_output_bytes(1), std::size_t{4});
    const auto output = ruvia::test::drain_output(server);
    const auto frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(output));
    EXPECT_TRUE(frame && frame->length_ == 4 && (frame->flags_ & 1U) != 0);
    EXPECT_EQ(output.size(), ruvia::http2_frame_header_bytes + 4);
    EXPECT_TRUE(!server.send_window_state(1));
}

TEST(Ruvia, http2_public_server_streaming_response_commit_plan_and_finish_are_public) {
    auto server = server_without_preface();
    const auto wire = server_request_wire({});
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
    auto request = server.next_event();
    const auto end = server.next_event();
    auto* request_head = request ? request->request_head() : nullptr;
    EXPECT_TRUE(request_head != nullptr);
    EXPECT_TRUE(end && end->message_end() != nullptr);
    (void)ruvia::test::drain_output(server);

    ruvia::http_response response;
    const auto committed = server.submit_streaming_response_head(1, std::move(response), ruvia::http_response_trailer_intent::present);
    EXPECT_TRUE(committed.has_value());
    if (committed) {
        EXPECT_TRUE(std::holds_alternative<ruvia::http_multiplexed_frames>(committed->framing()));
        EXPECT_TRUE(committed->head_disposition() == ruvia::http_response_stream_head_disposition::body_open);
        EXPECT_TRUE(committed->trailers_available());
    }
    ruvia::http_response duplicate;
    const auto rejected = server.submit_streaming_response_head(1, std::move(duplicate), ruvia::http_response_trailer_intent::none);
    EXPECT_FALSE(rejected.has_value());
    EXPECT_TRUE(!rejected && rejected.error() == ruvia::http_response_head_error::invalid_state);
    (void)ruvia::test::drain_output(server);

    const std::array<ruvia::http_header_view, 1> fields_value{{{"x-final", "done"}}};
    const auto trailers = ruvia::validate_http_response_trailers(fields_value);
    EXPECT_TRUE(server.submit_data(1, "body", ruvia::http_stream_end::keep_open, 65535).status_ == ruvia::http_data_submit_status::complete);
    EXPECT_TRUE(server.finish_response(1, trailers) == ruvia::http_finish_status::accepted);
    std::string frame_bytes;
    EXPECT_TRUE(server.drain_output_batch(1, frame_bytes).status_ == ruvia::http2_output_batch_status::drained);
    const auto trailer_frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(frame_bytes));
    EXPECT_TRUE(trailer_frame && trailer_frame->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data));
    frame_bytes.clear();
    EXPECT_TRUE(server.drain_output_batch(1, frame_bytes).status_ == ruvia::http2_output_batch_status::drained);
    const auto terminal = ruvia::parse_http2_frame_header(ruvia::as_bytes(frame_bytes));
    EXPECT_TRUE(terminal && terminal->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::headers));
    EXPECT_TRUE(terminal && (terminal->flags_ & 0x1U) != 0);
    EXPECT_TRUE(server.finish_response(1, trailers) == ruvia::http_finish_status::closed);
}

TEST(Ruvia, http2_public_queued_request_reset_preserves_later_compressed_fields) {
    ruvia::test::output_relay relay;
    auto [client, server] = connected_peers(relay);
    const std::array fields{ruvia::http_header_view{"x-repeated", "shared across request streams"}};
    const ruvia::http_request_head_view request{.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/repeated", .headers_ = fields};
    const auto first = client.submit_request_head(request);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(client.submit_reset(*first, ruvia::http2_error_code::cancel) == ruvia::http_submit_status::accepted);
    const auto second = client.submit_request_head(request);
    ASSERT_TRUE(second.has_value());
    relay.transfer(client, server);
    bool received_second = false;
    while (auto event = server.next_event()) {
        if (auto* head = event->request_head()) {
            if (head->stream_id() == *second) {
                const auto decoded = head->build_request();
                EXPECT_EQ(decoded.header("x-repeated"), std::optional<std::string_view>{"shared across request streams"});
                received_second = true;
            }
        }
    }
    EXPECT_TRUE(received_second);
    EXPECT_TRUE(!server.connection_error());
}

TEST(Ruvia, http2_public_outbound_table_changes_keep_bounded_decoder_state) {
    ruvia::test::output_relay relay;
    auto [client, server] = connected_peers(relay);
    ruvia::test::hpack_decoder decoder;
    unsigned generation = 0;
    for (const std::uint32_t capacity : {4096U, 0U, 65536U, 0U, 4096U}) {
        const auto settings = settings_frame(setting_payload(ruvia::http2_setting_id::header_table_size, capacity));
        ASSERT_TRUE(server.feed(settings) == ruvia::http2_feed_status::accepted);
        (void)ruvia::test::drain_output(server);
        decoder.set_max_dynamic_table_size((std::min)(capacity, std::uint32_t{4096}));
        for (unsigned round = 0; round != 3; ++round) {
            const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/table"});
            ASSERT_TRUE(submitted.has_value());
            relay.transfer(client, server);
            auto event = server.next_event();
            auto* head = event ? event->request_head() : nullptr;
            ASSERT_NE(head, nullptr);
            auto request_end = server.next_event();
            ASSERT_TRUE(request_end && request_end->message_end() != nullptr);
            const std::string value(2000, static_cast<char>('a' + generation++));
            ruvia::http_response response;
            response.header("x-first", value);
            response.header("x-second", value);
            response.header("Date", "Wed, 21 Oct 2015 07:28:00 GMT");
            ASSERT_TRUE(submit_buffered_response(server, head->stream_id(), response) == ruvia::http_submit_status::accepted);
            const auto output = ruvia::test::drain_output(server);
            unsigned matched = 0;
            const auto failure = decoder.decode(single_header_block(output), [&](std::string_view name, std::string_view decoded) {
                if (name == "x-first" || name == "x-second") {
                    EXPECT_EQ(decoded, value);
                    ++matched;
                }
                return true;
            });
            EXPECT_EQ(failure, ruvia::test::hpack_decode_status::accepted);
            EXPECT_EQ(matched, 2U);
        }
    }
    EXPECT_TRUE(!server.connection_error());
}

TEST(Ruvia, http2_public_connection_compression_keeps_credentials_never_indexed) {
    ruvia::test::output_relay relay;
    auto [client, server] = connected_peers(relay);
    ruvia::test::hpack_decoder request_decoder;
    ruvia::test::hpack_decoder response_decoder;
    const std::array credentials{ruvia::http_header_view{"Authorization", "Bearer test-only"}, ruvia::http_header_view{"Proxy-Authorization", "Basic dGVzdC1vbmx5"}, ruvia::http_header_view{"Cookie", "test-only=value"}};
    constexpr std::array<std::string_view, 3> wire_names{"authorization", "proxy-authorization", "cookie"};
    for (unsigned round = 0; round != 2; ++round) {
        const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/private", .headers_ = credentials});
        ASSERT_TRUE(submitted.has_value());
        const auto request_wire = ruvia::test::drain_output(client);
        const auto request_block = single_header_block(request_wire);
        std::array<bool, 3> matched{};
        ASSERT_EQ(request_decoder.decode(request_block, [&](std::string_view name, std::string_view value, bool never_indexed) {
            for (std::size_t i = 0; i < wire_names.size(); ++i) {
                if (name == wire_names[i] && value == credentials[i].value()) {
                    EXPECT_TRUE(never_indexed);
                    matched[i] = true;
                }
            }
            return true;
        }),
            ruvia::test::hpack_decode_status::accepted);
        for (const bool seen : matched) {
            EXPECT_TRUE(seen);
        }
        ASSERT_TRUE(server.feed(request_wire) == ruvia::http2_feed_status::accepted);
        auto request_event = server.next_event();
        auto* head = request_event ? request_event->request_head() : nullptr;
        ASSERT_NE(head, nullptr);
        const auto decoded = head->build_request();
        for (const auto& field : credentials) {
            EXPECT_EQ(decoded.header(field.name()), std::optional<std::string_view>{field.value()});
        }
        auto request_end = server.next_event();
        ASSERT_TRUE(request_end && request_end->message_end() != nullptr);
        ruvia::http_response response;
        response.header("Set-Cookie", "test-only=value; Path=/");
        response.header("x-repeated", "shared response field");
        response.header("Date", "Wed, 21 Oct 2015 07:28:00 GMT");
        ASSERT_TRUE(submit_buffered_response(server, head->stream_id(), response) == ruvia::http_submit_status::accepted);
        const auto response_wire = ruvia::test::drain_output(server);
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
        ASSERT_TRUE(client.feed(response_wire) == ruvia::http2_feed_status::accepted);
        auto response_event = client.next_event();
        ASSERT_TRUE(response_event && response_event->response_head() != nullptr);
        auto response_end = client.next_event();
        ASSERT_TRUE(response_end && response_end->message_end() != nullptr);
    }
    EXPECT_TRUE(!client.connection_error());
    EXPECT_TRUE(!server.connection_error());
}

TEST(Ruvia, http2_public_retried_data_and_trailers_keep_hpack_state_across_window_reopen) {
    for (const auto value_size : {ruvia::http2_default_max_frame_size - 12, ruvia::http2_default_max_frame_size - 11}) {
        {
            auto server = server_without_preface();
            const auto wire = server_request_wire({}, "GET");
            EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
            auto request = server.next_event();
            const auto end = server.next_event();
            auto* request_head = request ? request->request_head() : nullptr;
            EXPECT_TRUE(request_head != nullptr);
            EXPECT_TRUE(end && end->message_end() != nullptr);
            (void)ruvia::test::drain_output(server);

            const auto window_settings = settings_frame(setting_payload(ruvia::http2_setting_id::initial_window_size, 0));
            EXPECT_TRUE(server.feed(window_settings) == ruvia::http2_feed_status::accepted);
            EXPECT_TRUE(!server.next_event());
            (void)ruvia::test::drain_output(server);
            ruvia::http_response response;
            response.header("Date", "Wed, 21 Oct 2015 07:28:00 GMT");
            const auto committed = server.submit_streaming_response_head(1, std::move(response), ruvia::http_response_trailer_intent::present);
            EXPECT_TRUE(committed.has_value());
            (void)ruvia::test::drain_output(server);
            const auto blocked = server.submit_data(1, "z", ruvia::http_stream_end::keep_open, 1);
            EXPECT_TRUE(blocked.status_ == ruvia::http_data_submit_status::backpressured);
            EXPECT_EQ(blocked.consumed_bytes_, std::size_t{0});
            std::string value(value_size, 't');
            const auto expected = value;
            const std::array fields{ruvia::http_header_view{"x-tail", value}};
            const auto trailers = ruvia::validate_http_response_trailers(fields);

            const auto table_settings = settings_frame(setting_payload(ruvia::http2_setting_id::header_table_size, 0));
            EXPECT_TRUE(server.feed(table_settings) == ruvia::http2_feed_status::accepted);
            EXPECT_TRUE(!server.next_event());
            (void)ruvia::test::drain_output(server);
            std::string window_update;
            append_frame(window_update, ruvia::http2_frame_type::window_update, 0, 1, u32_bytes(1));
            EXPECT_TRUE(server.feed(window_update) == ruvia::http2_feed_status::accepted);
            EXPECT_TRUE(!server.next_event());
            EXPECT_TRUE(!server.wants_write());
            const auto submitted = server.submit_data(1, "z", ruvia::http_stream_end::keep_open, 1);
            EXPECT_TRUE(submitted.status_ == ruvia::http_data_submit_status::complete);
            EXPECT_EQ(submitted.consumed_bytes_, std::size_t{1});
            EXPECT_TRUE(server.finish_response(1, trailers) == ruvia::http_finish_status::accepted);
            value.assign(value_size, 'x');
            const auto output = ruvia::test::drain_output(server);
            std::string body;
            std::string encoded;
            unsigned header_runs = 0;
            bool headers_complete = false;
            for (std::size_t offset = 0; offset < output.size();) {
                const auto frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(std::string_view(output).substr(offset)));
                EXPECT_TRUE(frame.has_value());
                if (!frame) {
                    break;
                }
                const auto payload_offset = offset + ruvia::http2_frame_header_bytes;
                EXPECT_TRUE(frame->length_ <= output.size() - payload_offset);
                if (frame->length_ > output.size() - payload_offset) {
                    break;
                }
                const auto payload = std::string_view(output).substr(payload_offset, frame->length_);
                EXPECT_EQ(frame->stream_id_, std::uint32_t{1});
                if (frame->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data)) {
                    EXPECT_EQ(header_runs, 0u);
                    EXPECT_TRUE((frame->flags_ & 1) == 0);
                    body.append(payload);
                } else {
                    EXPECT_TRUE(!headers_complete);
                    if (frame->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::headers)) {
                        ++header_runs;
                        EXPECT_TRUE((frame->flags_ & 1) != 0);
                    } else {
                        EXPECT_TRUE(frame->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::continuation));
                        EXPECT_EQ(header_runs, 1u);
                    }
                    encoded.append(payload);
                    headers_complete = (frame->flags_ & 4) != 0;
                }
                offset = payload_offset + frame->length_;
            }
            EXPECT_EQ(body, "z");
            EXPECT_EQ(header_runs, 1u);
            EXPECT_TRUE(headers_complete);
            EXPECT_TRUE(encoded.starts_with('\x20'));
            ruvia::test::hpack_decoder decoder;
            decoder.set_max_dynamic_table_size(0);
            unsigned field_count = 0;
            const auto decoded = decoder.decode(encoded, [&](std::string_view name, std::string_view field_value) {
                ++field_count;
                EXPECT_EQ(name, "x-tail");
                EXPECT_EQ(field_value, expected);
                return true;
            });
            EXPECT_EQ(decoded, ruvia::test::hpack_decode_status::accepted);
            EXPECT_EQ(field_count, 1u);
            EXPECT_TRUE(!server.send_window_state(1));
        }
    }
}

TEST(Ruvia, http2_public_streaming_head_response_ends_at_headers) {
    ruvia::test::output_relay relay;
    auto client = ruvia::http2_connection::client();
    auto server = ruvia::http2_connection::server();
    constexpr std::array fields{ruvia::http_header_view{"TE", "Trailers"}};
    const auto submitted = client.submit_request_head({.method_ = "HEAD", .authority_ = "example.test", .headers_ = fields});
    ASSERT_TRUE(submitted.has_value());
    const auto stream_id = *submitted;
    relay.transfer(client, server);
    const auto request = server.next_event();
    ASSERT_TRUE(request && request->request_head());
    const auto built = request->request_head()->build_request();
    EXPECT_EQ(built.header("te"), "Trailers");
    const auto request_end = server.next_event();
    ASSERT_TRUE(request_end && request_end->message_end());

    ruvia::http_response response;
    response.header("Content-Length", "3");
    response.header("Trailer", "Content-Digest");
    response.header("Trailer", "ETag", ruvia::http_response_header_mode::append);
    const auto committed = server.submit_streaming_response_head(stream_id, std::move(response), ruvia::http_response_trailer_intent::present);
    ASSERT_TRUE(committed.has_value());
    EXPECT_EQ(committed->head_disposition(), ruvia::http_response_stream_head_disposition::message_ended);
    relay.transfer(server, client);
    const auto head = client.next_event();
    ASSERT_TRUE(head && head->response_head());
    EXPECT_TRUE(head->response_head()->stream_ended());
    const auto& headers = head->response_head()->head().headers();
    EXPECT_TRUE(std::ranges::empty(header_field_values(headers, "trailer")));
    EXPECT_TRUE(std::ranges::equal(header_field_values(headers, "content-length"), std::array<std::string_view, 1>{"3"}));
    const auto end = client.next_event();
    ASSERT_TRUE(end && end->message_end());
    EXPECT_EQ(end->message_end()->stream_id(), stream_id);
    EXPECT_EQ(end->message_end()->content_semantics(), ruvia::http_message_content_semantics::metadata_only);
    EXPECT_TRUE(end->message_end()->trailers().empty());
    EXPECT_FALSE(client.next_event());
    EXPECT_EQ(client.stream_receive_status(stream_id), ruvia::http2_stream_receive_status::closed);
}

TEST(Ruvia, http2_typed_trailer_lists_complete_both_message_halves) {
    for (const std::string_view body : {"abc", ""}) {
        SCOPED_TRACE(body);
        ruvia::test::output_relay relay;
        auto client = ruvia::http2_connection::client();
        auto server = ruvia::http2_connection::server();
        constexpr std::array request_declarations{std::string_view("Content-Digest, X-Trace"), std::string_view("X-Optional")};
        constexpr std::array te_values{std::string_view("TrAiLeRs,\ttrailers"), std::string_view("TRAILERS")};
        constexpr std::array fields{
            ruvia::http_header_view{"Trailer", request_declarations[0]},
            ruvia::http_header_view{"trailer", request_declarations[1]},
            ruvia::http_header_view{"TE", te_values[0]},
            ruvia::http_header_view{"Te", te_values[1]},
        };
        // The second exchange omits TE: the declaration and trailer fields are
        // independent of whether the client advertises delivery support.
        const auto request_headers = std::span<const ruvia::http_header_view>(fields).first(body.empty() ? request_declarations.size() : fields.size());
        const auto submitted = client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .headers_ = request_headers, .content_ = ruvia::http_request_content_plan::streaming(ruvia::http_content_length(body.size()))});
        ASSERT_TRUE(submitted.has_value());
        const auto stream_id = *submitted;
        relay.transfer(client, server);
        const auto request = server.next_event();
        ASSERT_TRUE(request && request->request_head());
        const auto built = request->request_head()->build_request();
        EXPECT_TRUE(std::ranges::equal(header_field_values(built.headers(), "trailer"), request_declarations));
        EXPECT_TRUE(std::ranges::equal(header_field_values(built.headers(), "te"), std::span(te_values).first(body.empty() ? 0 : te_values.size())));
        EXPECT_FALSE(built.header("content-digest"));
        EXPECT_FALSE(server.next_event());

        ruvia::http_response response;
        const std::string_view length = body.empty() ? "0" : "3";
        response.header("Content-Length", length);
        response.header("Trailer", "Accept-Ranges, Content-Digest");
        response.header("Trailer", "ETag", ruvia::http_response_header_mode::append);
        const auto committed = server.submit_streaming_response_head(stream_id, std::move(response), ruvia::http_response_trailer_intent::present);
        ASSERT_TRUE(committed.has_value());
        relay.transfer(server, client);
        const auto head = client.next_event();
        ASSERT_TRUE(head && head->response_head());
        EXPECT_FALSE(head->response_head()->stream_ended());
        const auto& headers = head->response_head()->head().headers();
        EXPECT_TRUE(std::ranges::equal(header_field_values(headers, "trailer"), std::array<std::string_view, 2>{"Accept-Ranges, Content-Digest", "ETag"}));
        EXPECT_TRUE(std::ranges::empty(header_field_values(headers, "etag")));
        EXPECT_EQ(built.header("content-length"), length);
        EXPECT_TRUE(std::ranges::equal(header_field_values(headers, "content-length"), std::array<std::string_view, 1>{length}));
        EXPECT_FALSE(client.next_event());

        if (!body.empty()) {
            ASSERT_EQ(client.submit_data(stream_id, body, ruvia::http_stream_end::keep_open, body.size()).consumed_bytes_, body.size());
            ASSERT_EQ(server.submit_data(stream_id, body, ruvia::http_stream_end::keep_open, body.size()).consumed_bytes_, body.size());
            relay.transfer(client, server);
            relay.transfer(server, client);
            const auto upload = server.next_event();
            const auto download = client.next_event();
            ASSERT_TRUE(upload && upload->data() && download && download->data());
            EXPECT_EQ(upload->data()->text(), body);
            EXPECT_EQ(download->data()->text(), body);
        }
        EXPECT_FALSE(server.next_event());
        EXPECT_FALSE(client.next_event());

        const std::string_view digest = body.empty() ? "sha-256=:47DEQpj8HBSa+/TImW+5JCeuQeRkm5NMpJWZG3hSuFU=:" : "sha-256=:ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa0=:";
        const std::array response_trailers{ruvia::http_header_view{"Content-Digest", digest}, ruvia::http_header_view{"ETag", "\"v1\""}};
        EXPECT_EQ(server.submit_data(stream_id, "x").status_, ruvia::http_data_submit_status::invalid_message);
        ASSERT_EQ(server.finish_response(stream_id, ruvia::validate_http_response_trailers(response_trailers)), ruvia::http_finish_status::accepted);
        relay.transfer(server, client);
        const auto response_end = client.next_event();
        ASSERT_TRUE(response_end && response_end->message_end());
        EXPECT_EQ(response_end->message_end()->stream_id(), stream_id);
        EXPECT_TRUE(std::ranges::equal(header_field_values(response_end->message_end()->trailers(), "content-digest"), std::array{digest}));
        EXPECT_TRUE(std::ranges::equal(header_field_values(response_end->message_end()->trailers(), "etag"), std::array<std::string_view, 1>{"\"v1\""}));
        EXPECT_EQ(client.stream_receive_status(stream_id), ruvia::http2_stream_receive_status::ended);
        EXPECT_FALSE(server.next_event());

        const std::array request_trailers{ruvia::http_header_view{"Content-Digest", digest}, ruvia::http_header_view{"X-Trace", "complete"}};
        ASSERT_EQ(client.finish_request(stream_id, request_trailers), ruvia::http_finish_status::accepted);
        relay.transfer(client, server);
        const auto request_end = server.next_event();
        ASSERT_TRUE(request_end && request_end->message_end());
        EXPECT_EQ(request_end->message_end()->stream_id(), stream_id);
        EXPECT_TRUE(std::ranges::equal(header_field_values(request_end->message_end()->trailers(), "content-digest"), std::array{digest}));
        EXPECT_TRUE(std::ranges::equal(header_field_values(request_end->message_end()->trailers(), "x-trace"), std::array<std::string_view, 1>{"complete"}));
        EXPECT_EQ(server.stream_receive_status(stream_id), ruvia::http2_stream_receive_status::closed);
        EXPECT_EQ(client.stream_receive_status(stream_id), ruvia::http2_stream_receive_status::closed);
        EXPECT_FALSE(server.next_event());
        EXPECT_FALSE(client.next_event());
    }
}

TEST(Ruvia, http2_public_exact_length_response_keeps_trailers_with_its_own_stream) {
    auto client = prepared_client();
    const auto sibling = client.submit_request_head(ruvia::http_request_head_view{.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/next"});
    ASSERT_TRUE(sibling.has_value());
    const auto sibling_id = *sibling;
    (void)ruvia::test::drain_output(client);

    auto wire = settings_frame();
    std::string block;
    ruvia::test::hpack_encoder::encode_status(block, ruvia::http_status::ok);
    ruvia::test::hpack_encoder::encode_header(block, "content-length", "3");
    ruvia::test::hpack_encoder::encode_header(block, "trailer", "Content-Digest, ETag");
    append_header_section(wire, 1, block, false, false);
    block.clear();
    ruvia::test::hpack_encoder::encode_status(block, ruvia::http_status::ok);
    ruvia::test::hpack_encoder::encode_header(block, "content-length", "4");
    append_header_section(wire, sibling_id, block, false, false);
    append_frame(wire, ruvia::http2_frame_type::data, 0, 1, "ab");
    append_frame(wire, ruvia::http2_frame_type::data, 0x1, sibling_id, "next");
    append_frame(wire, ruvia::http2_frame_type::data, 0, 1, "c");
    ASSERT_EQ(client.feed(wire), ruvia::http2_feed_status::accepted);

    const auto head = client.next_event();
    ASSERT_TRUE(head && head->response_head());
    EXPECT_EQ(head->response_head()->stream_id(), 1U);
    EXPECT_FALSE(head->response_head()->stream_ended());
    EXPECT_EQ(head->response_head()->head().content_length(), 3U);
    const auto sibling_head = client.next_event();
    ASSERT_TRUE(sibling_head && sibling_head->response_head());
    EXPECT_EQ(sibling_head->response_head()->stream_id(), sibling_id);
    EXPECT_EQ(sibling_head->response_head()->head().content_length(), 4U);

    const auto first = client.next_event();
    ASSERT_TRUE(first && first->data());
    EXPECT_EQ(first->data()->stream_id(), 1U);
    EXPECT_EQ(first->data()->text(), "ab");
    const auto sibling_body = client.next_event();
    ASSERT_TRUE(sibling_body && sibling_body->data());
    EXPECT_EQ(sibling_body->data()->stream_id(), sibling_id);
    EXPECT_EQ(sibling_body->data()->text(), "next");
    const auto sibling_end = client.next_event();
    ASSERT_TRUE(sibling_end && sibling_end->message_end());
    EXPECT_EQ(sibling_end->message_end()->stream_id(), sibling_id);
    EXPECT_TRUE(sibling_end->message_end()->trailers().empty());
    const auto last = client.next_event();
    ASSERT_TRUE(last && last->data());
    EXPECT_EQ(last->data()->stream_id(), 1U);
    EXPECT_EQ(last->data()->text(), "c");
    EXPECT_FALSE(client.next_event());

    constexpr std::string_view digest = "sha-256=:ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa0=:";
    wire.clear();
    block.clear();
    ruvia::test::hpack_encoder::encode_header(block, "content-digest", digest);
    ruvia::test::hpack_encoder::encode_header(block, "etag", "\"v1\"");
    append_header_section(wire, 1, block, true, true);
    ASSERT_EQ(client.feed(wire), ruvia::http2_feed_status::accepted);
    const auto end = client.next_event();
    ASSERT_TRUE(end && end->message_end());
    EXPECT_EQ(end->message_end()->stream_id(), 1U);
    const auto trailers = end->message_end()->trailers();
    EXPECT_EQ(trailers.size(), 2U);
    EXPECT_TRUE(std::ranges::equal(header_field_values(trailers, "content-digest"), std::array{digest}));
    EXPECT_TRUE(std::ranges::equal(header_field_values(trailers, "etag"), std::array<std::string_view, 1>{"\"v1\""}));
    const auto& headers = head->response_head()->head().headers();
    EXPECT_TRUE(std::ranges::empty(header_field_values(headers, "content-digest")));
    EXPECT_TRUE(std::ranges::empty(header_field_values(headers, "etag")));
    EXPECT_FALSE(client.next_event());
    EXPECT_FALSE(client.connection_error());
}

TEST(Ruvia, http2_typed_connect_can_advertise_trailers_for_a_non_2xx_response) {
    ruvia::test::output_relay relay;
    auto client = ruvia::http2_connection::client();
    auto server = ruvia::http2_connection::server();
    constexpr std::array fields{ruvia::http_header_view{"TE", "trailers"}};
    const auto submitted = client.submit_request_head({.method_ = "CONNECT", .authority_ = "example.test:443", .headers_ = fields});
    ASSERT_TRUE(submitted.has_value());
    const auto stream_id = *submitted;
    relay.transfer(client, server);
    const auto request = server.next_event();
    ASSERT_TRUE(request && request->request_head());
    const auto built = request->request_head()->build_request();
    EXPECT_EQ(built.header("te"), "trailers");
    EXPECT_FALSE(server.next_event());

    constexpr std::string_view digest = "sha-256=:47DEQpj8HBSa+/TImW+5JCeuQeRkm5NMpJWZG3hSuFU=:";
    constexpr std::array trailers{ruvia::http_header_view{"Content-Digest", digest}};
    ruvia::http_response response;
    response.status(ruvia::http_status::forbidden);
    response.header("Content-Length", "0");
    response.header("Trailer", "Content-Digest");
    const auto committed = server.submit_streaming_response_head(stream_id, std::move(response), ruvia::http_response_trailer_intent::present);
    ASSERT_TRUE(committed.has_value());
    relay.transfer(server, client);
    const auto head = client.next_event();
    ASSERT_TRUE(head && head->response_head());
    EXPECT_EQ(head->response_head()->head().status(), ruvia::http_status::forbidden);
    EXPECT_TRUE(std::ranges::equal(header_field_values(head->response_head()->head().headers(), "trailer"), std::array<std::string_view, 1>{"Content-Digest"}));
    EXPECT_FALSE(client.next_event());
    ASSERT_EQ(server.finish_response(stream_id, ruvia::validate_http_response_trailers(trailers)), ruvia::http_finish_status::accepted);
    relay.transfer(server, client);
    const auto end = client.next_event();
    ASSERT_TRUE(end && end->message_end());
    EXPECT_EQ(end->message_end()->stream_id(), stream_id);
    EXPECT_TRUE(std::ranges::equal(header_field_values(end->message_end()->trailers(), "content-digest"), std::array{digest}));
    relay.transfer(client, server);
    EXPECT_EQ(server.stream_receive_status(stream_id), ruvia::http2_stream_receive_status::closed);
    EXPECT_EQ(client.stream_receive_status(stream_id), ruvia::http2_stream_receive_status::closed);
    EXPECT_FALSE(server.next_event());
    EXPECT_FALSE(client.next_event());
}

TEST(Ruvia, http2_public_transformed_coding_ows_preserves_response_framing) {
    // A complete gzip representation of an empty payload; the coded body still
    // has twenty bytes that must be framed independently of its decoded size.
    constexpr std::string_view encoded("\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\x03\x03\x00\x00\x00\x00\x00\x00\x00\x00\x00", 20);
    for (const bool replace_body : {false, true}) {
        for (const std::string_view coding : {" \tgzip\t "}) {
            auto client = prepared_client();
            auto server = ruvia::http2_connection::server({});
            const auto wire = server_request_wire({}, "GET");
            EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
            auto request = server.next_event();
            EXPECT_TRUE(request && request->request_head());
            const auto request_end = server.next_event();
            EXPECT_TRUE(request_end && request_end->message_end());
            ruvia::http_response response;
            response.body(replace_body ? "old representation" : encoded);
            response.header("ETag", "\"v1\"");
            response.header("Content-Length", "999");
            if (replace_body) {
                std::string replacement(encoded);
                response.replace_body_with_content_encoding(std::move(replacement), coding);
            } else {
                response.apply_content_encoding(coding);
            }
            EXPECT_TRUE(submit_buffered_response(server, 1, response) == ruvia::http_submit_status::accepted);
            const auto response_wire = ruvia::test::drain_output(server);
            EXPECT_TRUE(client.feed(response_wire) == ruvia::http2_feed_status::accepted);
            const auto head = client.next_event();
            EXPECT_TRUE(head && head->response_head());
            if (head && head->response_head()) {
                const auto& fields = head->response_head()->head().headers();
                const auto find_value = [&](std::string_view name) {
                    const auto found = std::find_if(fields.begin(), fields.end(), [name](const auto& field) {
                        return field.name() == name;
                    });
                    return found == fields.end() ? std::string_view{} : found->value();
                };
                EXPECT_EQ(find_value("content-encoding"), "gzip");
                EXPECT_EQ(find_value("content-length"), "20");
                EXPECT_EQ(find_value("etag"), "W/\"v1\"");
            }
            auto body = client.next_event();
            auto* chunk = body ? body->data() : nullptr;
            EXPECT_TRUE(chunk != nullptr);
            if (chunk != nullptr) {
                EXPECT_EQ(chunk->text(), encoded);
                (void)std::move(*chunk).take_credit();
            }
            const auto end = client.next_event();
            EXPECT_TRUE(end && end->message_end() && end->message_end()->stream_id() == 1);
            EXPECT_TRUE(!client.next_event());
            EXPECT_TRUE(!client.connection_error());
        }
    }
}

TEST(Ruvia, http2_public_empty_buffered_head_matches_get_content_length) {
    for (const std::string_view method : {std::string_view("GET"), std::string_view("HEAD")}) {
        auto client = prepared_client();
        auto server = ruvia::http2_connection::server({});
        const auto wire = server_request_wire({}, method);
        EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
        auto request = server.next_event();
        EXPECT_TRUE(request && request->request_head());
        const auto request_end = server.next_event();
        EXPECT_TRUE(request_end && request_end->message_end());
        ruvia::http_response response;
        response.body("");
        const auto plan = ruvia::plan_buffered_http_response_write(request->request_head()->build_request().known_method(), response);
        const auto submitted = server.submit_response_head(1, response, plan);
        EXPECT_TRUE(submitted.has_value());
        const auto response_wire = ruvia::test::drain_output(server);
        EXPECT_TRUE(client.feed(response_wire) == ruvia::http2_feed_status::accepted);
        const auto head = client.next_event();
        EXPECT_TRUE(head && head->response_head());
        if (head && head->response_head()) {
            const auto& fields = head->response_head()->head().headers();
            const auto found = std::find_if(fields.begin(), fields.end(), [](const auto& field) {
                return field.name() == "content-length";
            });
            EXPECT_TRUE(found != fields.end());
            if (found != fields.end()) {
                EXPECT_EQ(found->value(), "0");
            }
        }
        const auto end = client.next_event();
        EXPECT_TRUE(end && end->message_end() && end->message_end()->stream_id() == 1);
        EXPECT_TRUE(!client.next_event());
        EXPECT_TRUE(!client.connection_error());
    }
}

TEST(Ruvia, http2_public_server_submits_buffered_response_head_and_returns_write_plan) {
    auto server = server_without_preface();
    const auto wire = server_request_wire({});
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
    auto request = server.next_event();
    const auto end = server.next_event();
    auto* request_head = request ? request->request_head() : nullptr;
    EXPECT_TRUE(request_head != nullptr);
    EXPECT_TRUE(end && end->message_end() != nullptr);
    (void)ruvia::test::drain_output(server);

    ruvia::http_response response;
    const auto stale_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::post, response);
    response.body("payload");
    response.header("Connection", "close");
    const auto wrong_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::head, response);
    const auto mismatch = server.submit_response_head(1, response, wrong_plan);
    EXPECT_FALSE(mismatch.has_value());
    EXPECT_TRUE(!mismatch && mismatch.error() == ruvia::http_response_head_error::response_plan_mismatch);
    const auto stale = server.submit_response_head(1, response, stale_plan);
    ASSERT_FALSE(stale.has_value());
    EXPECT_EQ(stale.error(), ruvia::http_response_head_error::response_plan_mismatch);
    const auto write_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::post, response);
    const auto forbidden = server.submit_response_head(1, response, write_plan);
    ASSERT_FALSE(forbidden.has_value());
    EXPECT_EQ(forbidden.error(), ruvia::http_response_head_error::invalid_message);
    EXPECT_FALSE(server.wants_write());
    response.remove_header("Connection");
    const auto submitted = server.submit_response_head(1, response, write_plan);
    EXPECT_TRUE(submitted.has_value());
    if (submitted) {
        EXPECT_TRUE(submitted->body_plan().response_status() == ruvia::http_status::ok);
        EXPECT_TRUE(submitted->send_body());
        EXPECT_TRUE(submitted->content_length() == 7);
    }
    const auto head_output = ruvia::test::drain_output(server);
    const auto head = ruvia::parse_http2_frame_header(ruvia::as_bytes(head_output));
    EXPECT_TRUE(head && head->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::headers));
    EXPECT_TRUE(head && (head->flags_ & 0x1U) == 0);
    EXPECT_TRUE(server.submit_data(1, "payload", ruvia::http_stream_end::end_stream, 65535).status_ == ruvia::http_data_submit_status::complete);
}

TEST(Ruvia, http2_public_response_head_submit_exposes_shared_failure_values) {
    auto closed = ruvia::http2_connection::server({});
    ruvia::http_response closed_response;
    const auto closed_buffered = closed.submit_response_head(1, closed_response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, closed_response));
    EXPECT_FALSE(closed_buffered.has_value());
    EXPECT_TRUE(!closed_buffered && closed_buffered.error() == ruvia::http_response_head_error::closed);
    const auto closed_streaming = closed.submit_streaming_response_head(1, ruvia::http_response(), ruvia::http_response_trailer_intent::none);
    EXPECT_FALSE(closed_streaming.has_value());
    EXPECT_TRUE(!closed_streaming && closed_streaming.error() == ruvia::http_response_head_error::closed);

    auto client = prepared_client();
    ruvia::http_response client_response;
    const auto invalid_state = client.submit_streaming_response_head(1, std::move(client_response), ruvia::http_response_trailer_intent::none);
    EXPECT_FALSE(invalid_state.has_value());
    EXPECT_TRUE(!invalid_state && invalid_state.error() == ruvia::http_response_head_error::invalid_state);

    auto server = ruvia::http2_connection::server({});
    (void)ruvia::test::drain_output(server);
    const auto wire = server_request_wire({});
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
    auto request = server.next_event();
    const auto end = server.next_event();
    auto* request_head = request ? request->request_head() : nullptr;
    EXPECT_TRUE(request_head != nullptr);
    EXPECT_TRUE(end && end->message_end() != nullptr);
    (void)ruvia::test::drain_output(server);

    ruvia::http_response invalid_response;
    invalid_response.header("Content-Length", "invalid");
    const auto invalid_message = server.submit_streaming_response_head(1, std::move(invalid_response), ruvia::http_response_trailer_intent::none);
    EXPECT_FALSE(invalid_message.has_value());
    EXPECT_TRUE(!invalid_message && invalid_message.error() == ruvia::http_response_head_error::invalid_message);
    EXPECT_TRUE(!server.wants_write());
}

TEST(Ruvia, http2_public_response_head_validates_stable_representation_metadata) {
    for (const auto invalid : {ruvia::http_header_view{"Content-Type", "text plain"}, ruvia::http_header_view{"Content-Encoding", "gzip;q=1"}, ruvia::http_header_view{"Trailer", "Content-Length"}}) {
        for (const bool streaming : {false, true}) {
            auto server = server_without_preface();
            const auto wire = server_request_wire({});
            EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
            auto request = server.next_event();
            const auto end = server.next_event();
            auto* request_head = request ? request->request_head() : nullptr;
            EXPECT_TRUE(request_head != nullptr);
            EXPECT_TRUE(end && end->message_end() != nullptr);
            (void)ruvia::test::drain_output(server);

            ruvia::http_response response;
            try {
                response.header(invalid.name(), invalid.value());
            } catch (const std::invalid_argument&) {
                continue;
            }
            if (streaming) {
                const auto rejected = server.submit_streaming_response_head(1, std::move(response), ruvia::http_response_trailer_intent::none);
                EXPECT_FALSE(rejected.has_value());
                if (!rejected) {
                    EXPECT_TRUE(rejected.error() == ruvia::http_response_head_error::invalid_message);
                }
            } else {
                const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::post, response);
                const auto rejected = server.submit_response_head(1, response, plan);
                EXPECT_FALSE(rejected.has_value());
                if (!rejected) {
                    EXPECT_TRUE(rejected.error() == ruvia::http_response_head_error::invalid_message);
                }
            }
            EXPECT_TRUE(!server.wants_write());
        }
    }
}

// The handler's `chunked` Transfer-Encoding is the framework-owned framing hint
// on HTTP/2 as on HTTP/1: the writer omits it, so the peer receives a valid
// head instead of a connection-specific field (RFC 9113 section 8.2.2).
TEST(Ruvia, http2_public_response_head_omits_chunked_transfer_encoding_hint) {
    for (const auto status : {ruvia::http_status::ok, ruvia::http_status::no_content, ruvia::http_status::not_modified}) {
        for (const bool streaming : {false, true}) {
            auto client = prepared_client();
            auto server = ruvia::http2_connection::server({});
            const auto wire = server_request_wire({}, "GET");
            EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
            auto request = server.next_event();
            const auto request_end = server.next_event();
            auto* request_head = request ? request->request_head() : nullptr;
            EXPECT_TRUE(request_head != nullptr);
            EXPECT_TRUE(request_end && request_end->message_end() != nullptr);

            ruvia::http_response response;
            response.status(status);
            response.header("Transfer-Encoding", "ChUnKeD");
            if (streaming) {
                const auto committed = server.submit_streaming_response_head(1, std::move(response), ruvia::http_response_trailer_intent::none);
                EXPECT_TRUE(committed.has_value());
                if (committed && committed->head_disposition() == ruvia::http_response_stream_head_disposition::body_open) {
                    EXPECT_TRUE(server.submit_data(1, {}, ruvia::http_stream_end::end_stream, 65535).status_ == ruvia::http_data_submit_status::complete);
                }
            } else {
                const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
                EXPECT_TRUE(server.submit_response_head(1, response, plan).has_value());
            }

            const auto response_wire = ruvia::test::drain_output(server);
            EXPECT_TRUE(client.feed(response_wire) == ruvia::http2_feed_status::accepted);
            const auto head = client.next_event();
            EXPECT_TRUE(head && head->response_head());
            if (head && head->response_head()) {
                const auto fields = head->response_head()->head().headers();
                EXPECT_TRUE(std::none_of(fields.begin(), fields.end(), [](const auto& field) {
                    return field.name() == "transfer-encoding";
                }));
            }
            const auto end = client.next_event();
            EXPECT_TRUE(end && end->message_end() && end->message_end()->stream_id() == 1);
            EXPECT_TRUE(!client.connection_error());
        }
    }
}

// Any other Transfer-Encoding claims a coding the writer never applies and
// stays a rejected connection-specific field, with nothing queued.
TEST(Ruvia, http2_public_response_head_rejects_transfer_encoding_other_than_chunked) {
    for (const std::string_view coding : {"gzip", "gzip, chunked", "", "chunked, chunked"}) {
        for (const bool streaming : {false, true}) {
            auto server = server_without_preface();
            const auto wire = server_request_wire({});
            EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
            auto request = server.next_event();
            const auto end = server.next_event();
            auto* request_head = request ? request->request_head() : nullptr;
            EXPECT_TRUE(request_head != nullptr);
            EXPECT_TRUE(end && end->message_end() != nullptr);
            (void)ruvia::test::drain_output(server);

            ruvia::http_response response;
            response.header("Transfer-Encoding", coding);
            std::optional<ruvia::http_response_head_error> error;
            if (streaming) {
                const auto rejected = server.submit_streaming_response_head(1, std::move(response), ruvia::http_response_trailer_intent::none);
                if (!rejected) {
                    error = rejected.error();
                }
            } else {
                const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::post, response);
                const auto rejected = server.submit_response_head(1, response, plan);
                if (!rejected) {
                    error = rejected.error();
                }
            }
            EXPECT_TRUE(error == ruvia::http_response_head_error::invalid_message);
            EXPECT_TRUE(!server.wants_write());
        }
    }
}

TEST(Ruvia, http2_public_dropped_request_event_is_standalone_and_explicit_reset_abandons_stream) {
    auto server = server_without_preface();
    const auto wire = server_request_wire({});
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
    (void)ruvia::test::drain_output(server);

    {
        const auto request = server.next_event();
        EXPECT_TRUE(request && request->request_head() != nullptr);
    }

    EXPECT_TRUE(!server.wants_write());
    EXPECT_TRUE(server.submit_reset(1, ruvia::http2_error_code::cancel) == ruvia::http_submit_status::accepted);
    const auto output = ruvia::test::drain_output(server);
    const auto frame = ruvia::parse_http2_frame_header(ruvia::as_bytes(output));
    EXPECT_TRUE(frame.has_value());
    EXPECT_TRUE(frame && frame->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream));
    EXPECT_TRUE(frame && frame->stream_id_ == 1);
}

TEST(Ruvia, http2_public_data_credit_endpoint_survives_connection_destruction_without_aba) {
    auto escaped_credit = [&]() {
        auto client = prepared_client();
        const auto wire = client_response_wire("x");
        (void)client.feed(wire);
        (void)client.next_event();
        auto chunk = client.next_event();
        return std::move(*chunk->data()).take_credit();
    }();
    EXPECT_TRUE(escaped_credit.valid());

    // Destroying the credit returns it only to its own connection state, even
    // if a new connection reuses the destroyed connection's storage.
    auto other = prepared_client();
    (void)ruvia::test::drain_output(other);
    (void)ruvia::http_received_data_credit(std::move(escaped_credit));
    EXPECT_TRUE(!other.wants_write());
    EXPECT_TRUE(!other.connection_error());
}

TEST(Ruvia, http2_public_request_views_survive_connection_move_assignment) {
    // Keep caller-owned input alive so this test isolates the connection's decoded storage.
    const auto wire = server_request_wire("x");
    std::optional<ruvia::http2_event> escaped_request;
    std::optional<ruvia::http2_event> escaped_chunk;

    auto server = server_without_preface();
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);

    auto request = server.next_event();
    EXPECT_TRUE(request && request->request_head() != nullptr);
    if (request) {
        escaped_request.emplace(std::move(*request));
    }
    auto chunk = server.next_event();
    EXPECT_TRUE(chunk && chunk->data() != nullptr);
    if (chunk) {
        escaped_chunk.emplace(std::move(*chunk));
    }

    // Move assignment destroys the old implementation while the standalone request head and data event remain alive.
    auto replacement = ruvia::http2_connection::server({});
    server = std::move(replacement);

    const auto* request_head = escaped_request ? escaped_request->request_head() : nullptr;
    EXPECT_TRUE(request_head != nullptr);
    if (request_head != nullptr) {
        const std::string buffered_body = "x";
        const auto materialized = request_head->build_request(buffered_body);
        EXPECT_EQ(materialized.body(), buffered_body);
        EXPECT_EQ(materialized.body().data(), buffered_body.data());
        EXPECT_TRUE(materialized.method() == "POST");
        EXPECT_TRUE(materialized.target() == "/upload");
        EXPECT_TRUE(materialized.authority() == "example.test");
        const auto content_length = materialized.header("content-length");
        EXPECT_TRUE(content_length && *content_length == "1");
    }

    const auto* body = escaped_chunk ? escaped_chunk->data() : nullptr;
    EXPECT_TRUE(body != nullptr);
    if (body != nullptr) {
        EXPECT_TRUE(body->text() == "x");
    }
}

TEST(Ruvia, http2_public_stream_receive_status_is_a_read_only_snapshot) {
    auto client = ruvia::http2_connection::client({});
    const auto stream_id = client.submit_request_head(ruvia::http_request_head_view{.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming()});
    ASSERT_TRUE(stream_id.has_value());
    (void)ruvia::test::drain_output(client);
    EXPECT_TRUE(client.stream_receive_status(1) == ruvia::http2_stream_receive_status::open);
    EXPECT_TRUE(client.stream_receive_status(3) == ruvia::http2_stream_receive_status::closed);

    auto wire = client_response_wire({}, false, false);
    EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
    EXPECT_TRUE(client.stream_receive_status(1) == ruvia::http2_stream_receive_status::open);
    while (client.next_event()) {
    }

    std::string end_frame;
    append_frame(end_frame, ruvia::http2_frame_type::data, 0x1, 1, {});
    EXPECT_TRUE(client.feed(end_frame) == ruvia::http2_feed_status::accepted);
    EXPECT_TRUE(client.stream_receive_status(1) == ruvia::http2_stream_receive_status::ended);
    EXPECT_TRUE(client.finish_request(1) == ruvia::http_finish_status::accepted);
    EXPECT_TRUE(client.stream_receive_status(1) == ruvia::http2_stream_receive_status::closed);
}

TEST(Ruvia, http2_public_header_list_settings_changes_preserve_request_progress) {
    ruvia::test::output_relay relay;
    auto [client, server] = connected_peers(relay, {.receive_frame_metadata_ = true});
    const auto initial_settings = client.next_event();
    ASSERT_TRUE(initial_settings && initial_settings->received_settings());
    while (client.next_event()) {
    }

    constexpr std::string_view authority = "example.test";
    constexpr std::string_view field_name = "x-phase";
    for (const std::string_view value : {"low", "restored"}) {
        const auto limit = static_cast<std::uint32_t>(regular_get_pseudo_field_bytes(authority) + 32 + field_name.size() + value.size());
        constexpr auto setting_id = ruvia::http2_setting_id::max_header_list_size;
        // This update comes from the test rather than the peer's session: collect its ACK here.
        const auto settings = settings_frame(setting_payload(setting_id, limit));
        ASSERT_EQ(client.feed(settings), ruvia::http2_feed_status::accepted);
        const auto event = client.next_event();
        ASSERT_TRUE(event && event->received_settings());
        ASSERT_EQ(event->received_settings()->size(), 1U);
        EXPECT_EQ(event->received_settings()->at(0).id_, setting_id);
        EXPECT_EQ(event->received_settings()->at(0).value_, limit);
        std::string acknowledgment;
        append_frame(acknowledgment, ruvia::http2_frame_type::settings, 0x1, 0, {});
        EXPECT_EQ(ruvia::test::drain_output(client), acknowledgment);

        const std::array fields{ruvia::http_header_view{field_name, value}};
        const auto submitted = client.submit_request_head({.authority_ = authority, .headers_ = fields});
        ASSERT_TRUE(submitted.has_value());
        const auto stream_id = *submitted;
        relay.transfer(client, server);
        const auto request = server.next_event();
        ASSERT_TRUE(request && request->request_head());
        EXPECT_EQ(request->request_head()->stream_id(), stream_id);
        const auto decoded_request = request->request_head()->build_request();
        EXPECT_EQ(decoded_request.header(field_name), value);
        const auto request_end = server.next_event();
        ASSERT_TRUE(request_end && request_end->message_end());

        ruvia::http_response response;
        response.status(ruvia::http_status::no_content);
        ASSERT_EQ(submit_buffered_response(server, stream_id, response), ruvia::http_submit_status::accepted);
        relay.transfer(server, client);
        const auto reply = client.next_event();
        ASSERT_TRUE(reply && reply->response_head());
        EXPECT_EQ(reply->response_head()->head().status(), ruvia::http_status::no_content);
        const auto response_end = client.next_event();
        ASSERT_TRUE(response_end && response_end->message_end());
        EXPECT_EQ(response_end->message_end()->stream_id(), stream_id);
        EXPECT_FALSE(client.next_event());
        EXPECT_FALSE(server.next_event());
    }
}

TEST(Ruvia, http2_public_encoded_header_budget_applies_to_each_frame_of_a_block) {
    constexpr std::uint32_t header_list_limit = 64;
    constexpr std::size_t encoded_limit = 4 * header_list_limit;
    constexpr std::uint8_t end_stream = 0x1;
    constexpr std::uint8_t end_headers = 0x4;
    constexpr std::uint8_t padded = 0x8;
    std::string block;
    ruvia::test::hpack_encoder::encode_header(block, ":status", "299");
    ASSERT_GT(block.size(), 1U);

    for (const bool fragmented : {false, true}) {
        for (const std::size_t excess : {0U, 1U}) {
            auto client = ruvia::http2_connection::client({.max_header_list_size_ = header_list_limit});
            const auto stream = client.submit_request_head({.authority_ = "example.test"});
            ASSERT_TRUE(stream);

            const auto padding = encoded_limit + excess - block.size() - 1;
            const auto first_fragment = fragmented ? block.size() - 1 : block.size();
            std::string payload(1, static_cast<char>(padding));
            payload.append(block, 0, first_fragment);
            payload.append(padding, '\0');

            auto wire = settings_frame();
            const auto response_offset = wire.size();
            const auto append_response = [&](ruvia::http_stream_id stream_id) {
                append_frame(wire, ruvia::http2_frame_type::headers, static_cast<std::uint8_t>(end_stream | padded | (fragmented ? 0 : end_headers)), stream_id, payload);
                if (fragmented) {
                    append_frame(wire, ruvia::http2_frame_type::continuation, end_headers, stream_id, std::string_view(block).substr(first_fragment));
                }
            };
            append_response(*stream);
            if (excess != 0) {
                EXPECT_EQ(client.feed(wire), ruvia::http2_feed_status::protocol_failure);
                EXPECT_EQ(client.connection_error(), ruvia::http2_error_code::compression_error);
                EXPECT_FALSE(client.header_block_in_progress());
                EXPECT_FALSE(client.next_event());
            } else {
                const auto next_stream = client.submit_request_head({.authority_ = "example.test"});
                ASSERT_TRUE(next_stream);
                append_response(*next_stream);

                const std::string_view input(wire);
                const auto cut = response_offset + ruvia::http2_frame_header_bytes;
                ASSERT_EQ(client.feed(input.substr(0, cut)), ruvia::http2_feed_status::accepted);
                EXPECT_TRUE(client.header_block_in_progress());
                EXPECT_FALSE(client.next_event());
                ASSERT_EQ(client.feed(input.substr(cut)), ruvia::http2_feed_status::accepted);
                EXPECT_FALSE(client.header_block_in_progress());
                for (const auto id : {*stream, *next_stream}) {
                    const auto response = client.next_event();
                    ASSERT_TRUE(response && response->response_head());
                    EXPECT_EQ(response->response_head()->stream_id(), id);
                    EXPECT_EQ(response->response_head()->head().status().value(), 299U);
                    const auto end = client.next_event();
                    ASSERT_TRUE(end && end->message_end());
                    EXPECT_EQ(end->message_end()->stream_id(), id);
                }
                EXPECT_FALSE(client.next_event());
            }
        }
    }
}

TEST(Ruvia, http2_public_encoded_header_budget_applies_to_push_promises) {
    constexpr std::uint32_t header_list_limit = 64;
    auto client = ruvia::http2_connection::client({.enable_push_ = true, .max_header_list_size_ = header_list_limit});
    const auto parent = client.submit_request_head({.authority_ = "example.test"});
    ASSERT_TRUE(parent);

    std::string payload("\0\0\0\0\2", 5);  // Pad Length and promised stream ID.
    append_request_fields(payload, "GET", "/");
    const auto padding = 4 * header_list_limit + 1 - payload.size();
    payload.front() = static_cast<char>(padding);
    payload.append(padding, '\0');

    auto wire = settings_frame();
    append_frame(wire, ruvia::http2_frame_type::push_promise, 0xC, *parent, payload);
    EXPECT_EQ(client.feed(wire), ruvia::http2_feed_status::protocol_failure);
    EXPECT_EQ(client.connection_error(), ruvia::http2_error_code::compression_error);
    EXPECT_FALSE(client.next_event());
}

TEST(Ruvia, http2_early_hints_keeps_ordered_links_separate_from_final_head) {
    ruvia::test::output_relay relay;
    auto [client, server] = connected_peers(relay);

    const auto submitted = client.submit_request_head({.authority_ = "example.test"});
    ASSERT_TRUE(submitted.has_value());
    const auto stream_id = *submitted;
    relay.transfer(client, server);

    constexpr std::array hints{
        ruvia::http_header_view{"Link", R"(</style.css>; rel=preload; title="screen, print")"},
        ruvia::http_header_view{"X-Hint", "warm"},
        ruvia::http_header_view{"LINK", "</app.js>; rel=preload"},
    };
    ASSERT_EQ(server.submit_interim_response_head(stream_id, ruvia::http_interim_response_head(ruvia::http_status::early_hints, hints)), ruvia::http_submit_status::accepted);
    constexpr std::array next_hints{ruvia::http_header_view{"Link", "</font.woff2>; rel=preload; as=font"}};
    ASSERT_EQ(server.submit_interim_response_head(stream_id, ruvia::http_interim_response_head(ruvia::http_status::early_hints, next_hints)), ruvia::http_submit_status::accepted);
    ruvia::http_response response;
    response.status(ruvia::http_status::no_content);
    response.header("Link", "</index>; rel=canonical");
    ASSERT_EQ(submit_buffered_response(server, stream_id, response), ruvia::http_submit_status::accepted);
    relay.transfer(server, client);

    const auto hint = client.next_event();
    ASSERT_TRUE(hint && hint->informational_head());
    const auto& head = hint->informational_head()->head();
    EXPECT_EQ(head.status(), ruvia::http_status::early_hints);
    const auto fields = head.headers();
    ASSERT_EQ(fields.size(), hints.size());
    EXPECT_EQ(fields[0].name(), "link");
    EXPECT_EQ(fields[1].name(), "x-hint");
    EXPECT_EQ(fields[2].name(), "link");
    for (std::size_t index = 0; index < hints.size(); ++index) {
        EXPECT_EQ(fields[index].value(), hints[index].value());
    }

    const auto next_hint = client.next_event();
    ASSERT_TRUE(next_hint && next_hint->informational_head());
    const auto& next_head = next_hint->informational_head()->head();
    EXPECT_EQ(next_head.status(), ruvia::http_status::early_hints);
    EXPECT_EQ(next_head.header("link"), next_hints.front().value());
    EXPECT_FALSE(next_head.header("x-hint"));

    const auto final = client.next_event();
    ASSERT_TRUE(final && final->response_head());
    EXPECT_EQ(final->response_head()->head().status(), ruvia::http_status::no_content);
    EXPECT_EQ(final->response_head()->head().header("link"), "</index>; rel=canonical");
    EXPECT_FALSE(final->response_head()->head().header("x-hint"));
    const auto end = client.next_event();
    ASSERT_TRUE(end && end->message_end());
    EXPECT_EQ(end->message_end()->stream_id(), stream_id);
}

TEST(Ruvia, http2_public_header_list_budget_includes_request_and_response_pseudo_fields) {
    ruvia::test::output_relay relay;
    auto [client, server] = connected_peers(relay);

    constexpr std::string_view authority = "example.test";
    constexpr std::string_view field_name = "x-note";
    constexpr std::string_view date = "Wed, 21 Oct 2015 07:28:00 GMT";
    constexpr auto request_value_size = ruvia::max_http_header_bytes - regular_get_pseudo_field_bytes(authority) - 32 - field_name.size();
    constexpr auto interim_value_size = ruvia::max_http_header_bytes - 2 * 32 - std::string_view(":status103").size() - field_name.size();
    constexpr auto final_value_size = ruvia::max_http_header_bytes - 3 * 32 - std::string_view(":status204date").size() - date.size() - field_name.size();
    const std::string field_text(interim_value_size + 1, 'a');
    const std::string_view value = field_text;

    std::array fields{ruvia::http_header_view{field_name, value.substr(0, request_value_size + 1)}};
    const ruvia::http_request_head_view request{.authority_ = authority, .headers_ = fields};
    const auto oversized_request = client.submit_request_head(request);
    ASSERT_FALSE(oversized_request.has_value());
    EXPECT_EQ(oversized_request.error(), ruvia::http_submit_status::invalid_message);
    EXPECT_FALSE(client.wants_write());
    fields.front() = {field_name, value.substr(0, request_value_size)};
    const auto submitted = client.submit_request_head(request);
    ASSERT_TRUE(submitted.has_value());
    const auto stream_id = *submitted;
    EXPECT_EQ(stream_id, 1U);
    relay.transfer(client, server);
    const auto request_head = server.next_event();
    ASSERT_TRUE(request_head && request_head->request_head());
    const auto decoded_request = request_head->request_head()->build_request();
    EXPECT_TRUE(decoded_request.header(field_name) == fields.front().value());
    const auto request_end = server.next_event();
    ASSERT_TRUE(request_end && request_end->message_end());

    fields.front() = {field_name, value};
    EXPECT_EQ(server.submit_interim_response_head(stream_id, ruvia::http_interim_response_head(ruvia::http_status::early_hints, fields)), ruvia::http_submit_status::invalid_message);
    EXPECT_FALSE(server.wants_write());
    fields.front() = {field_name, value.substr(0, interim_value_size)};
    ASSERT_EQ(server.submit_interim_response_head(stream_id, ruvia::http_interim_response_head(ruvia::http_status::early_hints, fields)), ruvia::http_submit_status::accepted);
    relay.transfer(server, client);
    const auto hint = client.next_event();
    ASSERT_TRUE(hint && hint->informational_head());
    EXPECT_EQ(hint->informational_head()->head().status(), ruvia::http_status::early_hints);
    EXPECT_TRUE(hint->informational_head()->head().header(field_name) == fields.front().value());
    EXPECT_FALSE(client.next_event());

    ruvia::http_response response;
    response.status(ruvia::http_status::no_content);
    response.header("Date", date);
    response.header(field_name, value.substr(0, final_value_size + 1));
    const auto rejected = server.submit_response_head(stream_id, response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response));
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error(), ruvia::http_response_head_error::invalid_message);
    EXPECT_FALSE(server.wants_write());
    const auto final_value = value.substr(0, final_value_size);
    response.header(field_name, final_value);
    ASSERT_EQ(submit_buffered_response(server, stream_id, response), ruvia::http_submit_status::accepted);
    relay.transfer(server, client);
    const auto final = client.next_event();
    ASSERT_TRUE(final && final->response_head());
    EXPECT_EQ(final->response_head()->head().status(), ruvia::http_status::no_content);
    EXPECT_TRUE(final->response_head()->head().header(field_name) == final_value);
    const auto response_end = client.next_event();
    ASSERT_TRUE(response_end && response_end->message_end());
    EXPECT_EQ(response_end->message_end()->stream_id(), stream_id);
    EXPECT_FALSE(client.next_event());
}

TEST(Ruvia, http2_request_field_count_matches_materialized_request) {
    for (const bool explicit_host : {false, true}) {
        SCOPED_TRACE(explicit_host);
        ruvia::test::output_relay relay;
        auto [client, server] = connected_peers(relay);

        // The two Cookie lines occupy one materialized field and Host occupies
        // one whether explicit or synthesized from :authority.
        std::vector<ruvia::http_header_view> fields{{"cookie", "a=1"}, {"cookie", "b=2"}};
        if (explicit_host) {
            fields.emplace_back("host", "example.test");
        }
        fields.resize(fields.size() + ruvia::max_http_header_fields - 1, {"x-note", "value"});
        const auto rejected = client.submit_request_head({.authority_ = "example.test", .headers_ = fields});
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(rejected.error(), ruvia::http_submit_status::invalid_message);
        EXPECT_FALSE(client.wants_write());

        fields.pop_back();
        const auto submitted = client.submit_request_head({.authority_ = "example.test", .headers_ = fields});
        ASSERT_TRUE(submitted.has_value());
        EXPECT_EQ(*submitted, 1U);
        relay.transfer(client, server);
        const auto event = server.next_event();
        ASSERT_TRUE(event && event->request_head());
        const auto request = event->request_head()->build_request();
        EXPECT_EQ(request.headers().size(), ruvia::max_http_header_fields);
        EXPECT_EQ(request.header("host"), "example.test");
        EXPECT_EQ(request.header("cookie"), "a=1; b=2");
    }
}

TEST(Ruvia, http2_response_field_count_includes_generated_regular_fields) {
    ruvia::test::output_relay relay;
    auto [client, server] = connected_peers(relay);

    const auto submitted = client.submit_request_head({.authority_ = "example.test"});
    ASSERT_TRUE(submitted.has_value());
    const auto stream_id = *submitted;
    relay.transfer(client, server);

    std::array<ruvia::http_header_view, ruvia::max_http_header_fields + 1> hints;
    hints.fill({"link", "</style.css>; rel=preload; as=style"});
    const auto all_hints = std::span<const ruvia::http_header_view>(hints);
    EXPECT_EQ(server.submit_interim_response_head(stream_id, ruvia::http_interim_response_head(ruvia::http_status::early_hints, all_hints)), ruvia::http_submit_status::invalid_message);
    EXPECT_FALSE(server.wants_write());
    ASSERT_EQ(server.submit_interim_response_head(stream_id, ruvia::http_interim_response_head(ruvia::http_status::early_hints, all_hints.first(ruvia::max_http_header_fields))), ruvia::http_submit_status::accepted);
    relay.transfer(server, client);
    const auto hint = client.next_event();
    ASSERT_TRUE(hint && hint->informational_head());
    EXPECT_EQ(hint->informational_head()->head().headers().size(), ruvia::max_http_header_fields);

    ruvia::http_response response;
    const std::string payload(173, 'p');
    response.body(payload);
    for (std::size_t i = 0; i < ruvia::max_http_header_fields - 2; ++i) {
        response.header("X-Note", "value", ruvia::http_response_header_mode::append);
    }
    response.header("X-Extra", "another note");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    constexpr std::time_t generated_date{1'700'000'000};
    const auto rejected = server.submit_response_head(stream_id, response, plan, generated_date);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error(), ruvia::http_response_head_error::invalid_message);
    EXPECT_FALSE(server.wants_write());

    response.remove_header("X-Extra");
    ASSERT_TRUE(server.submit_response_head(stream_id, response, plan, generated_date).has_value());
    ASSERT_EQ(server.submit_data(stream_id, response.body(), ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
    relay.transfer(server, client);
    const auto final = client.next_event();
    ASSERT_TRUE(final && final->response_head());
    const auto& head = final->response_head()->head();
    EXPECT_EQ(head.headers().size(), ruvia::max_http_header_fields);
    EXPECT_EQ(head.header("x-note"), "value");
    EXPECT_EQ(head.header("date"), "Tue, 14 Nov 2023 22:13:20 GMT");
    EXPECT_EQ(head.header("content-length"), "173");
    const auto body = client.next_event();
    ASSERT_TRUE(body && body->data());
    EXPECT_EQ(body->data()->text(), payload);
    const auto end = client.next_event();
    ASSERT_TRUE(end && end->message_end());
}

TEST(Ruvia, http2_public_header_list_budget_rejects_oversized_trailers_without_ending_stream) {
    ruvia::test::output_relay relay;
    auto [client, server] = connected_peers(relay);

    const auto submitted = client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()});
    ASSERT_TRUE(submitted.has_value());
    const auto stream_id = *submitted;
    relay.transfer(client, server);
    const auto request = server.next_event();
    ASSERT_TRUE(request && request->request_head());
    EXPECT_FALSE(server.next_event());

    constexpr std::string_view field_name = "x-check";
    constexpr auto value_size = ruvia::max_http_header_bytes - field_name.size() - 32;
    const std::string value(value_size + 1, 'a');
    const std::array oversized{ruvia::http_header_view{field_name, value}};
    const std::array exact{ruvia::http_header_view{field_name, std::string_view(value).substr(0, value_size)}};
    ASSERT_EQ(client.finish_request(stream_id, oversized), ruvia::http_finish_status::invalid_message);
    EXPECT_FALSE(client.wants_write());
    ASSERT_EQ(client.finish_request(stream_id, exact), ruvia::http_finish_status::accepted);
    relay.transfer(client, server);
    const auto request_end = server.next_event();
    ASSERT_TRUE(request_end && request_end->message_end());
    const auto request_trailers = request_end->message_end()->trailers();
    ASSERT_EQ(request_trailers.size(), 1U);
    EXPECT_EQ(request_trailers.front().name(), field_name);
    EXPECT_TRUE(request_trailers.front().value() == exact.front().value());

    ruvia::http_response response;
    const auto committed = server.submit_streaming_response_head(stream_id, std::move(response), ruvia::http_response_trailer_intent::present);
    ASSERT_TRUE(committed.has_value());
    relay.transfer(server, client);
    const auto response_head = client.next_event();
    ASSERT_TRUE(response_head && response_head->response_head());
    EXPECT_FALSE(client.next_event());
    ASSERT_EQ(server.finish_response(stream_id, ruvia::validate_http_response_trailers(oversized)), ruvia::http_finish_status::invalid_message);
    EXPECT_FALSE(server.wants_write());
    ASSERT_EQ(server.finish_response(stream_id, ruvia::validate_http_response_trailers(exact)), ruvia::http_finish_status::accepted);
    relay.transfer(server, client);
    const auto response_end = client.next_event();
    ASSERT_TRUE(response_end && response_end->message_end());
    EXPECT_EQ(response_end->message_end()->stream_id(), stream_id);
    const auto response_trailers = response_end->message_end()->trailers();
    ASSERT_EQ(response_trailers.size(), 1U);
    EXPECT_EQ(response_trailers.front().name(), field_name);
    EXPECT_TRUE(response_trailers.front().value() == exact.front().value());
    EXPECT_FALSE(client.next_event());
}

TEST(Ruvia, http2_received_response_trailer_count_is_bounded) {
    for (const bool over_limit : {false, true}) {
        SCOPED_TRACE(over_limit);
        const auto count = ruvia::max_http_header_fields + static_cast<std::size_t>(over_limit);
        auto client = prepared_client();
        auto wire = settings_frame();
        std::string block;
        ruvia::test::hpack_encoder::encode_status(block, ruvia::http_status::ok);
        append_header_section(wire, 1, block, false, false);
        block.clear();
        for (std::size_t i = 0; i < count; ++i) {
            ruvia::test::hpack_encoder::encode_header(block, "server-timing", "db;dur=5");
        }
        append_header_section(wire, 1, block, true, false);
        ASSERT_EQ(client.feed(wire), ruvia::http2_feed_status::accepted);

        bool ended = false;
        bool reset = false;
        while (auto event = client.next_event()) {
            if (const auto* end = event->message_end()) {
                ended = true;
                EXPECT_EQ(end->trailers().size(), count);
            } else if (const auto* closed = event->stream_closed()) {
                reset = closed->try_http2_error() == ruvia::http2_error_code::protocol_error;
            }
        }
        EXPECT_EQ(ended, !over_limit);
        EXPECT_EQ(reset, over_limit);
        EXPECT_FALSE(client.connection_error());
    }
}

TEST(Ruvia, http2_public_output_drain_enforces_undrained_control_frame_limits) {
    for (const auto type : {ruvia::http2_frame_type::ping, ruvia::http2_frame_type::settings}) {
        // A budget above 2000 isolates the undrained-output bound from the
        // non-progress frame budget.
        auto client = ruvia::http2_connection::client({.max_non_progress_frames_ = 4000});
        auto settings = settings_frame();
        EXPECT_TRUE(client.feed(settings) == ruvia::http2_feed_status::accepted);
        (void)ruvia::test::drain_output(client);

        std::string frame;
        append_frame(frame, type, 0, 0, type == ruvia::http2_frame_type::ping ? std::string_view("12345678") : std::string_view{});
        for (std::size_t count = 0; count < 1000; ++count) {
            EXPECT_TRUE(client.feed(frame) == ruvia::http2_feed_status::accepted);
        }
        std::string pending;
        for (std::size_t count = 0; count < 1000; ++count) {
            append_frame(pending, type, 0x1, 0, type == ruvia::http2_frame_type::ping ? std::string_view("12345678") : std::string_view{});
        }
        std::string output;
        ruvia::test::drain_output(client, output);
        EXPECT_TRUE(std::string_view(output) == pending);
        EXPECT_TRUE(!client.wants_write());
        for (std::size_t count = 0; count < 1000; ++count) {
            EXPECT_TRUE(client.feed(frame) == ruvia::http2_feed_status::accepted);
        }
        EXPECT_TRUE(!client.connection_error());
        EXPECT_TRUE(client.feed(frame) == ruvia::http2_feed_status::protocol_failure);
        EXPECT_TRUE(client.connection_error() == ruvia::http2_error_code::enhance_your_calm);
    }
}
