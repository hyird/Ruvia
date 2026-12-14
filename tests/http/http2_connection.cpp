#include "ruvia/http2_connection.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <limits>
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

#include "content_decoding_fixture.h"
#include "ruvia/http2_hpack.h"
#include "ruvia/http_codec_memory.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"

namespace {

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

void append_frame(std::string& wire, ruvia::http2_frame_type type, std::uint8_t flags, ruvia::http_stream_id stream_id, std::string_view payload_value) {
    std::array<char, ruvia::http2_frame_header_bytes> header_value{};
    if (stream_id > std::numeric_limits<std::uint32_t>::max() || !ruvia::encode_http2_frame_header(ruvia::as_mutable_bytes(std::span(header_value)), static_cast<std::uint32_t>(payload_value.size()), type, flags, static_cast<std::uint32_t>(stream_id))) {
        throw std::logic_error("invalid test HTTP/2 frame");
    }
    wire.append(header_value.data(), header_value.size());
    wire.append(payload_value);
}

void append_header_section(std::string& wire, ruvia::http_stream_id stream_id, std::string_view block, bool end_stream, bool fragmented) {
    const auto flags = static_cast<std::uint8_t>(end_stream ? 0x1 : 0);
    if (!fragmented) {
        append_frame(wire, ruvia::http2_frame_type::headers, static_cast<std::uint8_t>(flags | 0x4), stream_id, block);
        return;
    }
    const auto split = block.size() / 2;
    append_frame(wire, ruvia::http2_frame_type::headers, flags, stream_id, block.substr(0, split));
    append_frame(wire, ruvia::http2_frame_type::continuation, 0x4, stream_id, block.substr(split));
}

void append_peer_settings(std::string& wire) {
    append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
}

constexpr std::size_t regular_get_pseudo_field_bytes(std::string_view authority) {
    return 4 * 32 + std::string_view(":methodGET:schemehttps:authority:path/").size() + authority.size();
}

void append_response(std::string& wire, std::uint32_t stream_id, std::string_view status, std::string_view body = {}, std::string_view trailer_name = {}, std::string_view trailer_value = {}) {
    std::string block;
    ruvia::hpack_encoder::encode_header(block, ":status", status);
    const auto head_flags = static_cast<std::uint8_t>(0x4 | (body.empty() && trailer_name.empty() ? 0x1 : 0));
    append_frame(wire, ruvia::http2_frame_type::headers, head_flags, stream_id, block);
    if (!body.empty()) {
        append_frame(wire, ruvia::http2_frame_type::data, static_cast<std::uint8_t>(trailer_name.empty() ? 0x1 : 0), stream_id, body);
    }
    if (!trailer_name.empty()) {
        block.clear();
        ruvia::hpack_encoder::encode_header(block, trailer_name, trailer_value);
        append_frame(wire, ruvia::http2_frame_type::headers, 0x5, stream_id, block);
    }
}

std::string client_response_wire(std::string_view body, bool include_header = false, bool end_stream = true) {
    std::string block;
    ruvia::hpack_encoder::encode_status(block, ruvia::http_status::ok);
    if (include_header) {
        ruvia::hpack_encoder::encode_header(block, "x-test", "value");
    }

    std::string wire;
    append_peer_settings(wire);
    append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 1, block);
    append_frame(wire, ruvia::http2_frame_type::data, end_stream ? 0x1 : 0, 1, body);
    return wire;
}

std::string client_response_with_trailers_wire() {
    std::string wire;
    append_peer_settings(wire);
    std::string block;
    ruvia::hpack_encoder::encode_status(block, ruvia::http_status::ok);
    ruvia::hpack_encoder::encode_header(block, "x-test", "owned");
    append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 1, block);
    block.clear();
    ruvia::hpack_encoder::encode_header(block, "x-trace", "done");
    append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 1, block);
    return wire;
}

std::string server_request_wire(std::string_view body, std::string_view method = "POST", std::string_view expectation = {}, bool end_stream = true) {
    std::string block;
    ruvia::hpack_encoder::encode_header(block, ":method", method);
    ruvia::hpack_encoder::encode_header(block, ":scheme", "https");
    ruvia::hpack_encoder::encode_header(block, ":authority", "example.test");
    ruvia::hpack_encoder::encode_header(block, ":path", "/upload");
    ruvia::hpack_encoder::encode_header(block, "content-length", body.empty() ? "0" : "1");
    if (!expectation.empty()) {
        ruvia::hpack_encoder::encode_header(block, "expect", expectation);
    }

    std::string wire(ruvia::http2_client_preface);
    append_peer_settings(wire);
    const auto head_flags = static_cast<std::uint8_t>(0x4 | (end_stream && body.empty() ? 0x1 : 0));
    append_frame(wire, ruvia::http2_frame_type::headers, head_flags, 1, block);
    if (!body.empty()) {
        append_frame(wire, ruvia::http2_frame_type::data, end_stream ? 0x1 : 0, 1, body);
    }
    return wire;
}

ruvia::http2_connection prepared_client() {
    auto client = ruvia::http2_connection::client({});
    (void)ruvia::test::drain_output(client);
    const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/"});
    if (!submitted) {
        throw std::logic_error("test request was not submitted");
    }
    (void)ruvia::test::drain_output(client);
    return client;
}

ruvia::http2_connection prepared_client_method(std::string_view method) {
    auto client = ruvia::http2_connection::client({});
    (void)ruvia::test::drain_output(client);
    const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = method, .scheme_ = "https", .authority_ = "example.test", .target_ = "/"});
    if (!submitted) {
        throw std::logic_error("test request was not submitted");
    }
    (void)ruvia::test::drain_output(client);
    return client;
}

ruvia::http_submit_status submit_buffered_response(ruvia::http2_connection& server, ruvia::http_stream_id stream_id, const ruvia::http_response& response) {
    tl::expected<ruvia::http_buffered_response_write_plan, ruvia::http_response_head_error> head = tl::unexpected(ruvia::http_response_head_error::response_plan_mismatch);
    for (const auto method : {ruvia::http_known_method::get, ruvia::http_known_method::post, ruvia::http_known_method::options, ruvia::http_known_method::head, ruvia::http_known_method::put, ruvia::http_known_method::delete_, ruvia::http_known_method::patch, ruvia::http_known_method::connect, ruvia::http_known_method::unknown}) {
        head = server.submit_response_head(stream_id, response, ruvia::plan_buffered_http_response_write(method, response));
        if (head || head.error() != ruvia::http_response_head_error::response_plan_mismatch) {
            break;
        }
    }
    if (!head) {
        const auto error = head.error();
        if (error == ruvia::http_response_head_error::closed) {
            return ruvia::http_submit_status::closed;
        }
        if (error == ruvia::http_response_head_error::peer_stream_limit_reached) {
            return ruvia::http_submit_status::peer_capability_unavailable;
        }
        return ruvia::http_submit_status::invalid_state;
    }
    if (head->send_body()) {
        const auto data = server.submit_data(stream_id, response.body(), ruvia::http_stream_end::end_stream, response.body().size());
        if (data.status_ == ruvia::http_data_submit_status::closed) {
            return ruvia::http_submit_status::closed;
        }
        if (data.status_ != ruvia::http_data_submit_status::complete || data.consumed_bytes_ != response.body().size()) {
            return ruvia::http_submit_status::invalid_state;
        }
    }
    return ruvia::http_submit_status::accepted;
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
    std::string wire;
    append_peer_settings(wire);
    constexpr std::array<char, 4> refused_payload{0, 0, 0, 7};
    append_frame(wire, ruvia::http2_frame_type::rst_stream, 0, 1, std::string_view(refused_payload.data(), refused_payload.size()));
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
    append_frame(started_wire, ruvia::http2_frame_type::rst_stream, 0, 1, std::string_view(refused_payload.data(), refused_payload.size()));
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
        auto server = ruvia::http2_connection::server({});
        (void)ruvia::test::drain_output(server);
        std::string block;
        ruvia::hpack_encoder::encode_header(block, ":method", "GET");
        ruvia::hpack_encoder::encode_header(block, ":scheme", "https");
        ruvia::hpack_encoder::encode_header(block, ":authority", "example.test");
        ruvia::hpack_encoder::encode_header(block, ":path", "/");
        for (const auto crumb : test_case.crumbs_) {
            ruvia::hpack_encoder::encode_header(block, "cookie", crumb);
        }
        std::string wire(ruvia::http2_client_preface);
        append_peer_settings(wire);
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
    ruvia::hpack_encoder::encode_header(block, ":method", "GET");
    ruvia::hpack_encoder::encode_header(block, ":scheme", "https");
    ruvia::hpack_encoder::encode_header(block, ":path", "/items?q=1");
    ruvia::hpack_encoder::encode_header(block, "x-tag", "before");
    ruvia::hpack_encoder::encode_header(block, "cookie", "a=1");
    ruvia::hpack_encoder::encode_header(block, "cookie", "b=2");
    ruvia::hpack_encoder::encode_header(block, "host", "example.test");
    const std::string session = "session=" + std::string(256, 'x');
    ruvia::hpack_encoder::encode_header(block, "cookie", session);
    ruvia::hpack_encoder::encode_header(block, "x-tag", "after");
    ruvia::hpack_encoder::encode_header(block, "cookie", "c=3");
    std::string wire(ruvia::http2_client_preface);
    append_peer_settings(wire);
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
    auto server = ruvia::http2_connection::server({});
    (void)ruvia::test::drain_output(server);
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
    auto server = ruvia::http2_connection::server({});
    (void)ruvia::test::drain_output(server);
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
    std::string block;
    ruvia::hpack_encoder::encode_header(block, ":method", "GET");
    ruvia::hpack_encoder::encode_header(block, ":scheme", "https");
    ruvia::hpack_encoder::encode_header(block, ":authority", "example.test");
    ruvia::hpack_encoder::encode_header(block, ":path", "/next");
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

        constexpr std::array<char, 6> zero_window{0, 4, 0, 0, 0, 0};
        wire.clear();
        append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view(zero_window.data(), zero_window.size()));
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

    constexpr std::array<char, 6> zero_window{0, 4, 0, 0, 0, 0};
    wire.clear();
    append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view(zero_window.data(), zero_window.size()));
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

    constexpr std::array<char, 4> increment{0, 0, 0, 4};
    wire.clear();
    append_frame(wire, ruvia::http2_frame_type::window_update, 0, 1, std::string_view(increment.data(), increment.size()));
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
    auto client = ruvia::http2_connection::client({});
    auto server = ruvia::http2_connection::server({});
    relay.transfer(client, server);
    relay.transfer(server, client);
    relay.transfer(client, server);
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
    auto client = ruvia::http2_connection::client({});
    auto server = ruvia::http2_connection::server({});
    relay.transfer(client, server);
    relay.transfer(server, client);
    relay.transfer(client, server);
    ruvia::hpack_decoder decoder;
    unsigned generation = 0;
    for (const std::uint32_t capacity : {4096U, 0U, 65536U, 0U, 4096U}) {
        std::array<char, 6> setting{0, 1, 0, 0, 0, 0};
        for (unsigned i = 0; i != 4; ++i) {
            setting[i + 2] = static_cast<char>((capacity >> (24 - i * 8)) & 0xffU);
        }
        std::string settings;
        append_frame(settings, ruvia::http2_frame_type::settings, 0, 0, std::string_view(setting.data(), setting.size()));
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
            EXPECT_EQ(failure, ruvia::hpack_decode_status::accepted);
            EXPECT_EQ(matched, 2U);
        }
    }
    EXPECT_TRUE(!server.connection_error());
}

TEST(Ruvia, http2_public_connection_compression_keeps_credentials_never_indexed) {
    ruvia::test::output_relay relay;
    auto client = ruvia::http2_connection::client({});
    auto server = ruvia::http2_connection::server({});
    relay.transfer(client, server);
    relay.transfer(server, client);
    relay.transfer(client, server);
    const std::array credentials{ruvia::http_header_view{"Authorization", "Bearer test-only"}, ruvia::http_header_view{"Proxy-Authorization", "Basic dGVzdC1vbmx5"}, ruvia::http_header_view{"Cookie", "test-only=value"}};
    constexpr std::array<std::string_view, 3> wire_names{"authorization", "proxy-authorization", "cookie"};
    for (unsigned round = 0; round != 2; ++round) {
        const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/private", .headers_ = credentials});
        ASSERT_TRUE(submitted.has_value());
        const auto request_wire = ruvia::test::drain_output(client);
        const auto request_block = single_header_block(request_wire);
        for (std::size_t i = 0; i < credentials.size(); ++i) {
            std::string never_indexed;
            ruvia::hpack_encoder::encode_header(never_indexed, wire_names[i], credentials[i].value());
            EXPECT_NE(request_block.find(never_indexed), std::string_view::npos);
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
        std::string never_indexed;
        ruvia::hpack_encoder::encode_header(never_indexed, "set-cookie", "test-only=value; Path=/");
        EXPECT_NE(single_header_block(response_wire).find(never_indexed), std::string_view::npos);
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
            auto server = ruvia::http2_connection::server({});
            (void)ruvia::test::drain_output(server);
            const auto wire = server_request_wire({}, "GET");
            EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
            auto request = server.next_event();
            const auto end = server.next_event();
            auto* request_head = request ? request->request_head() : nullptr;
            EXPECT_TRUE(request_head != nullptr);
            EXPECT_TRUE(end && end->message_end() != nullptr);
            (void)ruvia::test::drain_output(server);

            constexpr std::array<char, 6> zero_window{0, 4, 0, 0, 0, 0};
            std::string window_settings;
            append_frame(window_settings, ruvia::http2_frame_type::settings, 0, 0, std::string_view(zero_window.data(), zero_window.size()));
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

            constexpr std::array<char, 6> zero_table{0, 1, 0, 0, 0, 0};
            std::string table_settings;
            append_frame(table_settings, ruvia::http2_frame_type::settings, 0, 0, std::string_view(zero_table.data(), zero_table.size()));
            EXPECT_TRUE(server.feed(table_settings) == ruvia::http2_feed_status::accepted);
            EXPECT_TRUE(!server.next_event());
            (void)ruvia::test::drain_output(server);
            constexpr std::array<char, 4> increment{0, 0, 0, 1};
            std::string window_update;
            append_frame(window_update, ruvia::http2_frame_type::window_update, 0, 1, std::string_view(increment.data(), increment.size()));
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
                const auto payload = output.substr(payload_offset, frame->length_);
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
            ruvia::hpack_decoder decoder;
            decoder.set_max_dynamic_table_size(0);
            unsigned field_count = 0;
            const auto decoded = decoder.decode(encoded, [&](std::string_view name, std::string_view field_value) {
                ++field_count;
                EXPECT_EQ(name, "x-tail");
                EXPECT_EQ(field_value, expected);
                return true;
            });
            EXPECT_EQ(decoded, ruvia::hpack_decode_status::accepted);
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

    std::string wire;
    append_peer_settings(wire);
    std::string block;
    ruvia::hpack_encoder::encode_status(block, ruvia::http_status::ok);
    ruvia::hpack_encoder::encode_header(block, "content-length", "3");
    ruvia::hpack_encoder::encode_header(block, "trailer", "Content-Digest, ETag");
    append_header_section(wire, 1, block, false, false);
    block.clear();
    ruvia::hpack_encoder::encode_status(block, ruvia::http_status::ok);
    ruvia::hpack_encoder::encode_header(block, "content-length", "4");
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
    ruvia::hpack_encoder::encode_header(block, "content-digest", digest);
    ruvia::hpack_encoder::encode_header(block, "etag", "\"v1\"");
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
    auto server = ruvia::http2_connection::server({});
    (void)ruvia::test::drain_output(server);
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

    auto server = ruvia::http2_connection::server({});
    (void)ruvia::test::drain_output(server);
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
    auto client = ruvia::http2_connection::client({.receive_frame_metadata_ = true});
    auto server = ruvia::http2_connection::server();
    relay.transfer(client, server);
    relay.transfer(server, client);
    relay.transfer(client, server);
    const auto initial_settings = client.next_event();
    ASSERT_TRUE(initial_settings && initial_settings->received_settings());
    while (client.next_event()) {
    }

    constexpr std::string_view authority = "example.test";
    constexpr std::string_view field_name = "x-phase";
    for (const std::string_view value : {"low", "restored"}) {
        const auto limit = static_cast<std::uint32_t>(regular_get_pseudo_field_bytes(authority) + 32 + field_name.size() + value.size());
        constexpr auto setting_id = ruvia::http2_setting_id::max_header_list_size;
        std::array<char, 6> payload{0, static_cast<char>(setting_id), 0, 0, 0, 0};
        for (std::size_t i = 0; i < 4; ++i) {
            payload[i + 2] = static_cast<char>((limit >> (24 - 8 * i)) & 0xffU);
        }
        // This update comes from the test rather than the peer's session: collect its ACK here.
        std::string settings;
        append_frame(settings, ruvia::http2_frame_type::settings, 0, 0, std::string_view(payload.data(), payload.size()));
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
    ruvia::hpack_encoder::encode_header(block, ":status", "299");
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

            std::string wire;
            append_peer_settings(wire);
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
    ruvia::hpack_encoder::encode_header(payload, ":method", "GET");
    ruvia::hpack_encoder::encode_header(payload, ":scheme", "https");
    ruvia::hpack_encoder::encode_header(payload, ":authority", "example.test");
    ruvia::hpack_encoder::encode_header(payload, ":path", "/");
    const auto padding = 4 * header_list_limit + 1 - payload.size();
    payload.front() = static_cast<char>(padding);
    payload.append(padding, '\0');

    std::string wire;
    append_peer_settings(wire);
    append_frame(wire, ruvia::http2_frame_type::push_promise, 0xC, *parent, payload);
    EXPECT_EQ(client.feed(wire), ruvia::http2_feed_status::protocol_failure);
    EXPECT_EQ(client.connection_error(), ruvia::http2_error_code::compression_error);
    EXPECT_FALSE(client.next_event());
}

TEST(Ruvia, http2_early_hints_keeps_ordered_links_separate_from_final_head) {
    ruvia::test::output_relay relay;
    auto client = ruvia::http2_connection::client();
    auto server = ruvia::http2_connection::server();
    relay.transfer(client, server);
    relay.transfer(server, client);
    relay.transfer(client, server);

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
    auto client = ruvia::http2_connection::client();
    auto server = ruvia::http2_connection::server();
    relay.transfer(client, server);
    relay.transfer(server, client);
    relay.transfer(client, server);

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
        auto client = ruvia::http2_connection::client();
        auto server = ruvia::http2_connection::server();
        relay.transfer(client, server);
        relay.transfer(server, client);
        relay.transfer(client, server);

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
    auto client = ruvia::http2_connection::client();
    auto server = ruvia::http2_connection::server();
    relay.transfer(client, server);
    relay.transfer(server, client);
    relay.transfer(client, server);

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
    auto client = ruvia::http2_connection::client();
    auto server = ruvia::http2_connection::server();
    relay.transfer(client, server);
    relay.transfer(server, client);
    relay.transfer(client, server);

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
        std::string wire;
        append_peer_settings(wire);
        std::string block;
        ruvia::hpack_encoder::encode_status(block, ruvia::http_status::ok);
        append_header_section(wire, 1, block, false, false);
        block.clear();
        for (std::size_t i = 0; i < count; ++i) {
            ruvia::hpack_encoder::encode_header(block, "server-timing", "db;dur=5");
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
        std::string settings;
        append_peer_settings(settings);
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

namespace {

ruvia::http2_connection started_server() {
    auto server = ruvia::http2_connection::server({});
    std::string handshake(ruvia::http2_client_preface);
    append_peer_settings(handshake);
    if (server.feed(handshake) != ruvia::http2_feed_status::accepted) {
        throw std::logic_error("test HTTP/2 handshake failed");
    }
    (void)ruvia::test::drain_output(server);
    return server;
}

// A complete GET head that leaves the request stream open.
void append_open_get_request(std::string& wire, std::uint32_t stream_id) {
    std::string block;
    ruvia::hpack_encoder::encode_header(block, ":method", "GET");
    ruvia::hpack_encoder::encode_header(block, ":scheme", "https");
    ruvia::hpack_encoder::encode_header(block, ":authority", "example.test");
    ruvia::hpack_encoder::encode_header(block, ":path", "/");
    append_frame(wire, ruvia::http2_frame_type::headers, 0x4, stream_id, block);
}

[[nodiscard]] std::string_view ping_payload(std::string_view frames) {
    while (frames.size() >= ruvia::http2_frame_header_bytes) {
        const auto header = ruvia::parse_http2_frame_header(ruvia::as_bytes(frames));
        if (!header) {
            break;
        }
        const auto payload = frames.substr(ruvia::http2_frame_header_bytes, header->length_);
        if (header->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::ping) && header->flags_ == 0) {
            return payload;
        }
        frames.remove_prefix(ruvia::http2_frame_header_bytes + header->length_);
    }
    return {};
}

struct goaway_frame final {
    std::uint32_t last_stream_id_;
    std::uint32_t error_code_;
};

[[nodiscard]] std::uint32_t read_u32(std::string_view bytes) {
    std::uint32_t value = 0;
    for (const auto byte : bytes.substr(0, 4)) {
        value = (value << 8) | static_cast<unsigned char>(byte);
    }
    return value;
}

// Every GOAWAY in whole frames.
[[nodiscard]] std::vector<goaway_frame> goaway_frames(std::string_view frames) {
    std::vector<goaway_frame> found;
    while (frames.size() >= ruvia::http2_frame_header_bytes) {
        const auto header = ruvia::parse_http2_frame_header(ruvia::as_bytes(frames));
        if (!header || frames.size() < ruvia::http2_frame_header_bytes + header->length_) {
            break;
        }
        const auto payload = frames.substr(ruvia::http2_frame_header_bytes, header->length_);
        if (header->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::goaway) && payload.size() >= 8) {
            found.push_back({read_u32(payload) & 0x7FFF'FFFFU, read_u32(payload.substr(4))});
        }
        frames.remove_prefix(ruvia::http2_frame_header_bytes + header->length_);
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
        auto client = ruvia::http2_connection::client({});
        (void)ruvia::test::drain_output(client);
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
        ruvia::hpack_encoder::encode_header(trailer, "x-trailer", "1");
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
    std::string handshake(ruvia::http2_client_preface);
    append_peer_settings(handshake);
    ASSERT_EQ(feed_drained(server, handshake, output), ruvia::http2_feed_status::accepted);
    EXPECT_EQ(server.received_stream_progress(), 0U);

    // Periodic keepalive PINGs and WINDOW_UPDATEs between completed exchanges
    // stay within a budget they exceed many times over in total.
    std::uint32_t stream_id = 1;
    for (std::size_t round = 0; round != 200; ++round, stream_id += 2) {
        std::string block;
        ruvia::hpack_encoder::encode_header(block, ":method", "GET");
        ruvia::hpack_encoder::encode_header(block, ":scheme", "https");
        ruvia::hpack_encoder::encode_header(block, ":authority", "example.test");
        ruvia::hpack_encoder::encode_header(block, ":path", "/");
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
    std::string handshake(ruvia::http2_client_preface);
    append_peer_settings(handshake);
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
    auto server = ruvia::http2_connection::server({});
    (void)ruvia::test::drain_output(server);

    std::string handshake(ruvia::http2_client_preface);
    append_peer_settings(handshake);
    EXPECT_TRUE(server.feed(handshake) == ruvia::http2_feed_status::accepted);
    (void)ruvia::test::drain_output(server);

    std::string malformed;
    ruvia::hpack_encoder::encode_header(malformed, ":method", "GET");
    ruvia::hpack_encoder::encode_header(malformed, ":scheme", "https");
    ruvia::hpack_encoder::encode_header(malformed, ":authority", "example.test");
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
            ruvia::hpack_encoder::encode_header(valid, ":path", "/");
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
    std::string settings;
    append_peer_settings(settings);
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
    ruvia::hpack_encoder::encode_header(malformed, "content-type", "text/plain");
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
            std::string settings;
            constexpr std::array<char, 6> zero_window{0, 4, 0, 0, 0, 0};
            append_frame(settings, ruvia::http2_frame_type::settings, 0, 0, blocked_window ? std::string_view(zero_window.data(), zero_window.size()) : std::string_view{});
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
        std::string settings;
        append_peer_settings(settings);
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
    std::string block;
    ruvia::hpack_encoder::encode_header(block, ":method", "POST");
    ruvia::hpack_encoder::encode_header(block, ":scheme", "https");
    ruvia::hpack_encoder::encode_header(block, ":authority", "example.test");
    ruvia::hpack_encoder::encode_header(block, ":path", "/upload");
    std::string wire(ruvia::http2_client_preface);
    append_peer_settings(wire);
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
        std::string wire;
        append_peer_settings(wire);
        std::string block;
        ruvia::hpack_encoder::encode_status(block, ruvia::http_status::ok);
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
    std::string wire;
    append_peer_settings(wire);
    std::string block;
    ruvia::hpack_encoder::encode_header(block, ":status", "103");
    ruvia::hpack_encoder::encode_header(block, "link", "</asset>; rel=preload");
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
        std::string wire;
        append_peer_settings(wire);
        std::string block;
        ruvia::hpack_encoder::encode_header(block, ":status", "103");
        ruvia::hpack_encoder::encode_header(block, "content-length", length);
        ruvia::hpack_encoder::encode_header(block, "trailer", "x-checksum");
        ruvia::hpack_encoder::encode_header(block, "date", "Sun, 06 Nov 1994 08:49:37 GMT");
        ruvia::hpack_encoder::encode_header(block, "date", "Mon, 07 Nov 1994 08:49:37 GMT");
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
        std::string wire;
        append_peer_settings(wire);
        std::string block;
        ruvia::hpack_encoder::encode_header(block, ":status", "103");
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
        std::string wire;
        append_peer_settings(wire);
        std::string block;
        ruvia::hpack_encoder::encode_header(block, ":status", status);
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
        std::string wire;
        append_peer_settings(wire);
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
        std::string wire;
        append_peer_settings(wire);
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
        std::string head;
        ruvia::hpack_encoder::encode_header(head, ":method", "GET");
        ruvia::hpack_encoder::encode_header(head, ":scheme", "https");
        ruvia::hpack_encoder::encode_header(head, ":authority", "example.test");
        ruvia::hpack_encoder::encode_header(head, ":path", "/owned");
        const auto field_offset = head.size();
        ruvia::hpack_encoder::encode_header(head, head_name, head_value);
        head[field_offset] = static_cast<char>(0x40);  // Literal with incremental indexing.
        std::string trailer;
        ruvia::hpack_encoder::encode_header(trailer, trailer_name, trailer_value);
        trailer[0] = static_cast<char>(0x40);
        std::string wire(ruvia::http2_client_preface);
        append_peer_settings(wire);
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
        ruvia::hpack_encoder::encode_status(head, ruvia::http_status::ok);
        const auto field_offset = head.size();
        ruvia::hpack_encoder::encode_header(head, head_name, head_value);
        head[field_offset] = static_cast<char>(0x40);
        std::string trailer;
        ruvia::hpack_encoder::encode_header(trailer, trailer_name, trailer_value);
        trailer[0] = static_cast<char>(0x40);
        std::string wire;
        append_peer_settings(wire);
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
    auto client = prepared_client_method("HEAD");
    std::string block;
    ruvia::hpack_encoder::encode_status(block, ruvia::http_status::reset_content);
    ruvia::hpack_encoder::encode_header(block, "content-length", "7");
    std::string wire;
    append_peer_settings(wire);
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
        auto client = prepared_client_method("GET");
        (void)ruvia::test::drain_output(client);
        std::string block;
        ruvia::hpack_encoder::encode_status(block, ruvia::http_status::reset_content);
        // Enough discarded bytes to cross the half-window WINDOW_UPDATE threshold.
        const std::string bulk(16384, 'e');
        constexpr int bulk_frames = 33;
        if (declared) {
            ruvia::hpack_encoder::encode_header(block, "content-length", std::to_string(bulk.size() * bulk_frames));
        }
        std::string wire;
        append_peer_settings(wire);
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
    auto client = prepared_client_method("GET");
    (void)ruvia::test::drain_output(client);
    std::string block;
    ruvia::hpack_encoder::encode_status(block, ruvia::http_status::reset_content);
    ruvia::hpack_encoder::encode_header(block, "content-length", "2");
    std::string wire;
    append_peer_settings(wire);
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
        auto client = prepared_client_method(method);
        std::string wire;
        append_peer_settings(wire);
        append_response(wire, 1, method == "HEAD" ? "200" : "304");
        EXPECT_TRUE(client.feed(wire) == ruvia::http2_feed_status::accepted);
        auto head = client.next_event();
        EXPECT_TRUE(head && head->response_head() != nullptr);
        auto end = client.next_event();
        EXPECT_TRUE(end && end->message_end() != nullptr);
        EXPECT_TRUE(end->message_end()->trailers().empty());
        EXPECT_TRUE(end->message_end()->content_semantics() == ruvia::http_message_content_semantics::metadata_only);
    }
    auto client = prepared_client_method("GET");
    std::string wire;
    append_peer_settings(wire);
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
        while (output.size() >= ruvia::http2_frame_header_bytes) {
            const auto header = ruvia::parse_http2_frame_header(ruvia::as_bytes(output));
            if (!header || output.size() < ruvia::http2_frame_header_bytes + header->length_) {
                return std::nullopt;
            }
            const auto payload = output.substr(ruvia::http2_frame_header_bytes, header->length_);
            if (header->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::goaway) && payload.size() >= 8) {
                std::uint32_t code = 0;
                for (const auto byte : payload.substr(4, 4)) {
                    code = (code << 8) | static_cast<unsigned char>(byte);
                }
                return code;
            }
            output.remove_prefix(ruvia::http2_frame_header_bytes + header->length_);
        }
        return std::nullopt;
    };
    {
        auto server = ruvia::http2_connection::server({});
        (void)ruvia::test::drain_output(server);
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
    std::string first_wire;
    append_peer_settings(first_wire);
    append_response(first_wire, 1, "200", "a", {}, {});
    EXPECT_TRUE(first_client.feed(first_wire) == ruvia::http2_feed_status::accepted);
    (void)first_client.next_event();
    auto first_event = first_client.next_event();
    auto first_credit = std::move(*first_event->data()).take_credit();

    auto second_client = prepared_client();
    std::string second_wire;
    append_peer_settings(second_wire);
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

    std::string wire;
    append_peer_settings(wire);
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
    std::string block;
    ruvia::hpack_encoder::encode_header(block, ":method", "POST");
    ruvia::hpack_encoder::encode_header(block, ":scheme", "https");
    ruvia::hpack_encoder::encode_header(block, ":authority", "example.test");
    ruvia::hpack_encoder::encode_header(block, ":path", "/");
    ruvia::hpack_encoder::encode_header(block, "x-initial", initial_value);
    std::string wire(ruvia::http2_client_preface);
    append_peer_settings(wire);
    append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 1, block);
    EXPECT_TRUE(server.feed(wire) == ruvia::http2_feed_status::accepted);
    auto request = server.next_event();
    EXPECT_TRUE(request && request->request_head() != nullptr);
    const auto built_initial = request->request_head()->build_request();
    const auto borrowed = built_initial.header("x-initial");
    EXPECT_TRUE(borrowed && *borrowed == initial_value);

    block.clear();
    ruvia::hpack_encoder::encode_header(block, "x-trailer", trailer_value);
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
        std::string wire(ruvia::http2_client_preface);
        append_peer_settings(wire);
        std::string block;
        ruvia::hpack_encoder::encode_header(block, ":method", "POST");
        ruvia::hpack_encoder::encode_header(block, ":scheme", "https");
        ruvia::hpack_encoder::encode_header(block, ":authority", "example.test");
        ruvia::hpack_encoder::encode_header(block, ":path", "/");
        ruvia::hpack_encoder::encode_header(block, "content-length", "3");
        ruvia::hpack_encoder::encode_header(block, "trailer", "Content-Length, Host, bad field");
        append_header_section(wire, 1, block, false, true);
        append_frame(wire, ruvia::http2_frame_type::data, 0, 1, "abc");
        block.clear();
        ruvia::hpack_encoder::encode_header(block, "x-checksum", "kept");
        ruvia::hpack_encoder::encode_header(block, forbidden, forbidden == "host" ? "other.test" : "99");
        append_header_section(wire, 1, block, true, true);
        block.clear();
        ruvia::hpack_encoder::encode_header(block, ":method", "GET");
        ruvia::hpack_encoder::encode_header(block, ":scheme", "https");
        ruvia::hpack_encoder::encode_header(block, ":authority", "example.test");
        ruvia::hpack_encoder::encode_header(block, ":path", "/next");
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
    ruvia::http2_fingerprint_collector collector;
    ruvia::http2_frame_metadata settings_frame{};
    settings_frame.type_ = ruvia::http2_frame_type::settings;
    settings_frame.stream_id_ = 0;
    settings_frame.settings_[0] = {ruvia::http2_setting_id::header_table_size, 65536};
    settings_frame.settings_[1] = {ruvia::http2_setting_id::enable_push, 0};
    settings_frame.settings_[2] = {ruvia::http2_setting_id::initial_window_size, 6291456};
    settings_frame.settings_[3] = {ruvia::http2_setting_id::max_header_list_size, 262144};
    settings_frame.settings_count_ = 4;
    collector.observe_frame(settings_frame);

    ruvia::http2_frame_metadata wu_frame{};
    wu_frame.type_ = ruvia::http2_frame_type::window_update;
    wu_frame.stream_id_ = 0;
    wu_frame.window_increment_ = 15663105;
    collector.observe_frame(wu_frame);

    ruvia::http2_frame_metadata pri_frame{};
    pri_frame.type_ = ruvia::http2_frame_type::priority;
    pri_frame.stream_id_ = 3;
    pri_frame.priority_ = ruvia::http2_received_priority{.stream_id_ = 3, .stream_dependency_ = 0, .weight_ = 201, .exclusive_ = false};
    collector.observe_frame(pri_frame);

    collector.observe_header({.stream_id_ = 1, .phase_ = ruvia::http2_header_observation_phase::begin});
    for (const std::string_view pseudo : {":method", ":authority", ":scheme", ":path"}) {
        collector.observe_header({
            .stream_id_ = 1,
            .phase_ = ruvia::http2_header_observation_phase::field,
            .name_ = pseudo,
            .value_ = "x",
        });
    }
    collector.observe_header({
        .stream_id_ = 1,
        .phase_ = ruvia::http2_header_observation_phase::field,
        .name_ = "user-agent",
        .value_ = "Ruvia",
    });
    collector.observe_header({.stream_id_ = 1, .phase_ = ruvia::http2_header_observation_phase::end});

    EXPECT_TRUE(collector.complete());
    EXPECT_FALSE(collector.failed());
    EXPECT_EQ(collector.fingerprint(), "1:65536;2:0;4:6291456;6:262144|15663105|3:0:0:201|m,a,s,p");
}

TEST(Ruvia, http2_fingerprint_collector_enforces_remaining_byte_budget_without_underflow) {
    ruvia::http2_fingerprint_collector collector({.max_frames_ = 32, .max_bytes_ = 16});
    ruvia::http2_frame_metadata first{};
    first.type_ = ruvia::http2_frame_type::window_update;
    first.stream_id_ = 0;
    first.window_increment_ = 1;
    first.payload_length_ = 4;  // 9 + 4 = 13 bytes seen; remaining = 3 < 9
    collector.observe_frame(first);
    ASSERT_FALSE(collector.failed());

    ruvia::http2_frame_metadata second{};
    second.type_ = ruvia::http2_frame_type::window_update;
    second.stream_id_ = 0;
    second.window_increment_ = 1;
    second.payload_length_ = 0;
    collector.observe_frame(second);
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

    std::optional<ruvia::http_stream_request_head_event> head;
    while (auto event = server.next_event()) {
        if (auto* request = event->request_head()) {
            head.emplace(std::move(*request));
        }
    }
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
        std::string wire(ruvia::http2_client_preface);
        append_peer_settings(wire);
        append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 1, std::string(16385, '\0'));
        EXPECT_EQ(server.feed(wire), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::frame_size_error);
    }
    {
        auto server = ruvia::http2_connection::server({.max_header_list_size_ = 1024});
        std::string wire(ruvia::http2_client_preface);
        append_peer_settings(wire);
        append_frame(wire, ruvia::http2_frame_type::continuation, 0x4, 1, std::string(5000, '\0'));
        EXPECT_EQ(server.feed(wire), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::protocol_error);
    }
    {
        auto server = ruvia::http2_connection::server({.max_header_list_size_ = 1024});
        std::string wire(ruvia::http2_client_preface);
        append_peer_settings(wire);
        append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 0, std::string(5000, '\0'));
        EXPECT_EQ(server.feed(wire), ruvia::http2_feed_status::protocol_failure);
        EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::protocol_error);
    }
    {
        auto server = ruvia::http2_connection::server({.max_header_list_size_ = 1024});
        std::string wire(ruvia::http2_client_preface);
        append_peer_settings(wire);
        std::string partial;
        ruvia::hpack_encoder::encode_header(partial, ":method", "GET");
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

TEST(Ruvia, http2_multiplex_progress_and_validated_trailers_fast_paths) {
    ruvia::test::output_relay relay;
    auto client = ruvia::http2_connection::client({});
    auto server = ruvia::http2_connection::server({});
    relay.transfer(client, server);
    // Initial client preface + SETTINGS marks connection-wide wake_all on server.
    EXPECT_TRUE(ruvia::detail::http_multiplex_progress_access::wake_all(server));
    ruvia::detail::http_multiplex_progress_access::clear(server);
    EXPECT_FALSE(ruvia::detail::http_multiplex_progress_access::wake_all(server));
    EXPECT_TRUE(ruvia::detail::http_multiplex_progress_access::dirty_streams(server).empty());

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
    ruvia::detail::http_multiplex_progress_access::clear(server);

    // Stream-specific WINDOW_UPDATE marks only that stream dirty.
    std::string window_wire;
    const std::array<char, 4> increment{0, 0, 0x04, 0};
    append_frame(window_wire, ruvia::http2_frame_type::window_update, 0, *stream_id, std::string_view(increment.data(), increment.size()));
    ASSERT_EQ(server.feed(window_wire), ruvia::http2_feed_status::accepted);
    EXPECT_FALSE(ruvia::detail::http_multiplex_progress_access::wake_all(server));
    const auto dirty = ruvia::detail::http_multiplex_progress_access::dirty_streams(server);
    ASSERT_EQ(dirty.size(), 1U);
    EXPECT_EQ(dirty.front(), *stream_id);

    // Validated trailers fast path preserves retained fields and charged trailer budget.
    std::string trailer_block;
    ruvia::hpack_encoder::encode_header(trailer_block, "x-checksum", "abc123");
    ruvia::hpack_encoder::encode_header(trailer_block, "content-length", "0");
    std::string trailer_wire;
    append_frame(trailer_wire, ruvia::http2_frame_type::headers, 0x5, *stream_id, trailer_block);
    ASSERT_EQ(server.feed(trailer_wire), ruvia::http2_feed_status::accepted);

    bool adopted = false;
    while (auto event = server.next_event()) {
        if (auto* end = event->message_end()) {
            ruvia::http_request_trailers trailers;
            const auto& budget = ruvia::detail::http_stream_event_access::trailer_budget(*end);
            EXPECT_GT(budget.bytes(), ruvia::http_trailer_section_budget().bytes());
            EXPECT_EQ(ruvia::detail::http_validated_trailers_access::adopt_validated(trailers, std::move(*end).take_trailers(), budget), ruvia::http_request_trailer_status::accepted);
            EXPECT_EQ(trailers.field("x-checksum"), std::optional<std::string_view>{"abc123"});
            EXPECT_FALSE(trailers.field("content-length").has_value());
            adopted = true;
        }
    }
    EXPECT_TRUE(adopted);
}
