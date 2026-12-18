#pragma once

#include <array>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>
#include <tl/expected.hpp>

#include "content_decoding_fixture.h"
#include "ruvia/byte_view.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "support/http2_hpack_fixture.h"

namespace ruvia::test::http2 {

struct connected_peers final {
    http2_connection client_;
    http2_connection server_;

    explicit connected_peers(output_relay& relay, http2_client_options client = {}, http2_server_options server = {}) :
        client_(http2_connection::client(client)),
        server_(http2_connection::server(server)) {
        relay.transfer(client_, server_);
        relay.transfer(server_, client_);
        relay.transfer(client_, server_);
    }
};

[[nodiscard]] inline http2_connection server_without_preface() {
    auto server = http2_connection::server();
    (void)drain_output(server);
    return server;
}

[[nodiscard]] inline http2_connection client_without_preface() {
    auto client = http2_connection::client();
    (void)drain_output(client);
    return client;
}

[[nodiscard]] inline bool try_append_frame(std::string& wire, http2_frame_type type, std::uint8_t flags, http_stream_id stream_id, std::string_view payload) {
    std::array<char, http2_frame_header_bytes> header{};
    if (!std::in_range<std::uint32_t>(stream_id) || !std::in_range<std::uint32_t>(payload.size()) || !encode_http2_frame_header(as_mutable_bytes(header), static_cast<std::uint32_t>(payload.size()), type, flags, static_cast<std::uint32_t>(stream_id))) {
        return false;
    }
    wire.append(header.data(), header.size());
    wire.append(payload);
    return true;
}

inline void append_frame(std::string& wire, http2_frame_type type, std::uint8_t flags, http_stream_id stream_id, std::string_view payload = {}) {
    if (!try_append_frame(wire, type, flags, stream_id, payload)) {
        throw std::logic_error("invalid test HTTP/2 frame");
    }
}

template <typename payload_type>
struct wire_frame final {
    http2_frame_header header_;
    payload_type payload_;

    [[nodiscard]] bool is(http2_frame_type type) const noexcept {
        return header_.type_ == static_cast<std::uint8_t>(type);
    }
};

// Borrow the payload from the input and leave an incomplete suffix untouched.
[[nodiscard]] inline std::optional<wire_frame<std::string_view>> next_frame(std::string_view& wire) {
    const auto header = parse_http2_frame_header(as_bytes(wire));
    if (!header || wire.size() < http2_frame_header_bytes + header->length_) {
        return std::nullopt;
    }
    const auto payload = wire.substr(http2_frame_header_bytes, header->length_);
    wire.remove_prefix(http2_frame_header_bytes + header->length_);
    return wire_frame<std::string_view>{*header, payload};
}

[[nodiscard]] inline std::uint32_t read_u32(std::string_view bytes) {
    std::uint32_t value = 0;
    for (const auto byte : bytes.substr(0, 4)) {
        value = (value << 8) | static_cast<unsigned char>(byte);
    }
    return value;
}

[[nodiscard]] inline std::string u32_bytes(std::uint32_t value) {
    return {static_cast<char>(value >> 24), static_cast<char>(value >> 16), static_cast<char>(value >> 8), static_cast<char>(value)};
}

inline void append_setting(std::string& payload, std::uint16_t id, std::uint32_t value) {
    payload.push_back(static_cast<char>(id >> 8));
    payload.push_back(static_cast<char>(id));
    payload.append(u32_bytes(value));
}

[[nodiscard]] inline std::string setting_payload(http2_setting_id id, std::uint32_t value) {
    std::string payload;
    append_setting(payload, static_cast<std::uint16_t>(id), value);
    return payload;
}

[[nodiscard]] inline std::string settings_frame(std::string_view payload = {}) {
    std::string wire;
    append_frame(wire, http2_frame_type::settings, 0, 0, payload);
    return wire;
}

[[nodiscard]] inline std::string client_preface(std::string_view settings = {}) {
    std::string wire(http2_client_preface);
    append_frame(wire, http2_frame_type::settings, 0, 0, settings);
    return wire;
}

inline void append_request_fields(std::string& block, std::string_view method, std::string_view path) {
    hpack_encoder::encode_header(block, ":method", method);
    hpack_encoder::encode_header(block, ":scheme", "https");
    hpack_encoder::encode_header(block, ":authority", "example.test");
    hpack_encoder::encode_header(block, ":path", path);
}

[[nodiscard]] inline std::string request_block(std::string_view method, std::string_view path) {
    std::string block;
    append_request_fields(block, method, path);
    return block;
}

inline void append_header_section(std::string& wire, http_stream_id stream_id, std::string_view block, bool end_stream, bool fragmented) {
    const auto flags = static_cast<std::uint8_t>(end_stream ? 0x1 : 0);
    if (!fragmented) {
        append_frame(wire, http2_frame_type::headers, static_cast<std::uint8_t>(flags | 0x4), stream_id, block);
        return;
    }
    const auto split = block.size() / 2;
    append_frame(wire, http2_frame_type::headers, flags, stream_id, block.substr(0, split));
    append_frame(wire, http2_frame_type::continuation, 0x4, stream_id, block.substr(split));
}

[[nodiscard]] inline std::string client_response_wire(std::string_view body, bool include_header = false, bool end_stream = true) {
    std::string block;
    hpack_encoder::encode_status(block, http_status::ok);
    if (include_header) {
        hpack_encoder::encode_header(block, "x-test", "value");
    }

    auto wire = settings_frame();
    append_frame(wire, http2_frame_type::headers, 0x4, 1, block);
    append_frame(wire, http2_frame_type::data, end_stream ? 0x1 : 0, 1, body);
    return wire;
}

[[nodiscard]] inline std::string server_request_wire(std::string_view body, std::string_view method = "POST", std::string_view expectation = {}, bool end_stream = true) {
    auto block = request_block(method, "/upload");
    hpack_encoder::encode_header(block, "content-length", body.empty() ? "0" : "1");
    if (!expectation.empty()) {
        hpack_encoder::encode_header(block, "expect", expectation);
    }

    auto wire = client_preface();
    const auto head_flags = static_cast<std::uint8_t>(0x4 | (end_stream && body.empty() ? 0x1 : 0));
    append_frame(wire, http2_frame_type::headers, head_flags, 1, block);
    if (!body.empty()) {
        append_frame(wire, http2_frame_type::data, end_stream ? 0x1 : 0, 1, body);
    }
    return wire;
}

// Drains every event of one fed request and keeps its standalone head.
[[nodiscard]] inline std::optional<http_stream_request_head_event> take_request_head(http2_connection& server) {
    std::optional<http_stream_request_head_event> head;
    while (auto event = server.next_event()) {
        if (auto* request = event->request_head()) {
            head.emplace(std::move(*request));
        }
    }
    return head;
}

[[nodiscard]] inline http_submit_status submit_buffered_response(http2_connection& server, http_stream_id stream_id, const http_response& response) {
    tl::expected<http_buffered_response_write_plan, http_response_head_error> head = tl::unexpected(http_response_head_error::response_plan_mismatch);
    for (const auto method : {http_known_method::get, http_known_method::post, http_known_method::options, http_known_method::head, http_known_method::put, http_known_method::delete_, http_known_method::patch, http_known_method::connect, http_known_method::unknown}) {
        head = server.submit_response_head(stream_id, response, plan_buffered_http_response_write(method, response));
        if (head || head.error() != http_response_head_error::response_plan_mismatch) {
            break;
        }
    }
    if (!head) {
        const auto error = head.error();
        if (error == http_response_head_error::closed) {
            return http_submit_status::closed;
        }
        if (error == http_response_head_error::peer_stream_limit_reached) {
            return http_submit_status::peer_stream_limit_reached;
        }
        return http_submit_status::invalid_state;
    }
    if (head->send_body()) {
        const auto data = server.submit_data(stream_id, response.body(), http_stream_end::end_stream, response.body().size());
        if (data.status_ == http_data_submit_status::closed) {
            return http_submit_status::closed;
        }
        if (data.status_ != http_data_submit_status::complete || data.consumed_bytes_ != response.body().size()) {
            return http_submit_status::invalid_state;
        }
    }
    return http_submit_status::accepted;
}

inline void append_response(std::string& wire, std::uint32_t stream_id, std::string_view status, std::string_view body = {}, std::string_view trailer_name = {}, std::string_view trailer_value = {}) {
    std::string block;
    hpack_encoder::encode_header(block, ":status", status);
    const auto head_flags = static_cast<std::uint8_t>(0x4 | (body.empty() && trailer_name.empty() ? 0x1 : 0));
    append_frame(wire, http2_frame_type::headers, head_flags, stream_id, block);
    if (!body.empty()) {
        append_frame(wire, http2_frame_type::data, static_cast<std::uint8_t>(trailer_name.empty() ? 0x1 : 0), stream_id, body);
    }
    if (!trailer_name.empty()) {
        block.clear();
        hpack_encoder::encode_header(block, trailer_name, trailer_value);
        append_frame(wire, http2_frame_type::headers, 0x5, stream_id, block);
    }
}

[[nodiscard]] inline http2_connection prepared_client(std::string_view method = "GET") {
    auto client = client_without_preface();
    const auto submitted = client.submit_request_head(http_request_head_view{.method_ = method, .scheme_ = "https", .authority_ = "example.test", .target_ = "/"});
    if (!submitted) {
        throw std::logic_error("test request was not submitted");
    }
    (void)drain_output(client);
    return client;
}

inline void take_upload_data(http2_connection& server, http_stream_id id, std::string_view bytes, http_stream_end fin, std::optional<http_received_data_credit>& credit) {
    while (!bytes.empty()) {
        auto event = server.next_event();
        ASSERT_TRUE(event && event->data());
        auto* chunk = event->data();
        EXPECT_EQ(chunk->stream_id(), id);
        ASSERT_FALSE(chunk->text().empty());
        ASSERT_TRUE(bytes.starts_with(chunk->text()));
        bytes.remove_prefix(chunk->text().size());
        auto chunk_credit = std::move(*chunk).take_credit();
        if (credit) {
            credit->merge(std::move(chunk_credit));
        } else {
            credit.emplace(std::move(chunk_credit));
        }
    }
    if (fin == http_stream_end::end_stream) {
        const auto end = server.next_event();
        ASSERT_TRUE(end && end->message_end());
        EXPECT_EQ(end->message_end()->stream_id(), id);
    }
}

}  // namespace ruvia::test::http2
