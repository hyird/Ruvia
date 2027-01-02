#pragma once

#if defined(RUVIA_ENABLE_HTTP2)

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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

inline constexpr std::uint8_t flag_end_stream = 0x1;
inline constexpr std::uint8_t flag_ack = 0x1;
inline constexpr std::uint8_t flag_end_headers = 0x4;
inline constexpr std::uint8_t flag_padded = 0x8;
inline constexpr std::uint8_t flag_priority = 0x20;

template <typename value_type, typename error_type>
[[nodiscard]] value_type require_http2(tl::expected<value_type, error_type>&& result) {
    if (!result) {
        throw std::logic_error("HTTP/2 test operation failed with error " + std::to_string(static_cast<unsigned>(result.error())));
    }
    return *std::move(result);
}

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

struct http2_pair final {
    output_relay relay_;
    http2_connection client_;
    http2_connection server_;

    explicit http2_pair(http2_client_options client = {}, http2_server_options server = {}) :
        client_(http2_connection::client(client)),
        server_(http2_connection::server(server)) {
        relay_.transfer(client_, server_);
        relay_.transfer(server_, client_);
        relay_.transfer(client_, server_);
    }

    void to_server() {
        relay_.transfer(client_, server_);
    }
    void to_client() {
        relay_.transfer(server_, client_);
    }
    [[nodiscard]] http2_feed_status feed_to_server() {
        return relay_.feed(client_, server_);
    }
    [[nodiscard]] http2_feed_status feed_to_client() {
        return relay_.feed(server_, client_);
    }

    [[nodiscard]] http_stream_id send_request(http_request_head_view head = {.authority_ = "example.test"}) {
        const auto id = require_http2(client_.submit_request_head(head));
        to_server();
        return id;
    }
};

[[nodiscard]] inline http2_connection server_without_preface(http2_server_options options = {}) {
    auto server = http2_connection::server(options);
    (void)drain_output(server);
    return server;
}

[[nodiscard]] inline http2_connection client_without_preface(http2_client_options options = {}) {
    auto client = http2_connection::client(options);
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

[[nodiscard]] inline std::string make_frame(http2_frame_type type, std::uint8_t flags, http_stream_id stream_id, std::string_view payload = {}) {
    std::string wire;
    append_frame(wire, type, flags, stream_id, payload);
    return wire;
}

template <typename payload_type>
struct wire_frame final {
    http2_frame_header header_;
    payload_type payload_;

    [[nodiscard]] bool is(http2_frame_type type) const noexcept {
        return header_.type_ == static_cast<std::uint8_t>(type);
    }
};

using owned_frame = wire_frame<std::string>;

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

[[nodiscard]] inline std::vector<owned_frame> take_frames(http2_connection& connection) {
    const auto output = drain_output(connection);
    std::string_view remaining(output);
    std::vector<owned_frame> frames;
    while (!remaining.empty()) {
        const auto frame = next_frame(remaining);
        if (!frame) {
            throw std::logic_error("invalid HTTP/2 test output");
        }
        frames.push_back({frame->header_, std::string(frame->payload_)});
    }
    return frames;
}

[[nodiscard]] inline bool has_frame(std::span<const owned_frame> frames, http2_frame_type type, std::uint32_t stream_id) {
    return std::ranges::any_of(frames, [&](const auto& frame) {
        return frame.is(type) && frame.header_.stream_id_ == stream_id;
    });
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
    return make_frame(http2_frame_type::settings, 0, 0, payload);
}

[[nodiscard]] inline std::string window_update_frame(http_stream_id stream_id, std::uint32_t increment) {
    return make_frame(http2_frame_type::window_update, 0, stream_id, u32_bytes(increment));
}

[[nodiscard]] inline std::string rst_stream_frame(http_stream_id stream_id, http2_error_code error) {
    return make_frame(http2_frame_type::rst_stream, 0, stream_id, u32_bytes(static_cast<std::uint32_t>(error)));
}

[[nodiscard]] inline std::string goaway_frame_wire(std::uint32_t last_stream_id, http2_error_code error = http2_error_code::no_error) {
    return make_frame(http2_frame_type::goaway, 0, 0, u32_bytes(last_stream_id) + u32_bytes(static_cast<std::uint32_t>(error)));
}

[[nodiscard]] inline std::string ping_frame(std::string_view payload = "12345678", bool ack = false) {
    return make_frame(http2_frame_type::ping, ack ? flag_ack : 0, 0, payload);
}

[[nodiscard]] inline std::string priority_payload(std::uint32_t dependency, unsigned weight, bool exclusive) {
    auto payload = u32_bytes(dependency | (exclusive ? 0x80000000U : 0));
    payload.push_back(static_cast<char>(weight - 1));
    return payload;
}

[[nodiscard]] inline std::string push_promise_frame(http_stream_id parent_id, std::uint32_t promised_id, std::string_view block, std::uint8_t flags = flag_end_headers) {
    return make_frame(http2_frame_type::push_promise, flags, parent_id, u32_bytes(promised_id) + std::string(block));
}

[[nodiscard]] inline std::string client_preface(std::string_view settings = {}) {
    std::string wire(http2_client_preface);
    append_frame(wire, http2_frame_type::settings, 0, 0, settings);
    return wire;
}

// The peer's preface and SETTINGS, plus its ACK of ours so that the advertised
// 1 MiB stream window is in force (RFC 9113 §6.5.3).
[[nodiscard]] inline std::string opening_wire() {
    auto wire = client_preface();
    append_frame(wire, http2_frame_type::settings, flag_ack, 0);
    return wire;
}

[[nodiscard]] inline std::string opening_wire(http_stream_id stream_id, std::string_view block, bool end_stream = true) {
    auto wire = client_preface();
    append_frame(wire, http2_frame_type::headers, static_cast<std::uint8_t>(flag_end_headers | (end_stream ? flag_end_stream : 0)), stream_id, block);
    return wire;
}

[[nodiscard]] inline http2_connection started_server(http2_server_options options = {}) {
    auto server = http2_connection::server(options);
    const auto preface = client_preface();
    if (server.feed(preface) != http2_feed_status::accepted) {
        throw std::logic_error("test HTTP/2 handshake failed");
    }
    (void)drain_output(server);
    return server;
}

struct goaway_info final {
    std::uint32_t last_stream_id_;
    std::uint32_t error_code_;
};

[[nodiscard]] inline std::optional<goaway_info> next_goaway(std::string_view& frames) {
    while (const auto frame = next_frame(frames)) {
        if (frame->is(http2_frame_type::goaway) && frame->payload_.size() >= 8) {
            return goaway_info{read_u32(frame->payload_) & 0x7FFF'FFFFU, read_u32(frame->payload_.substr(4))};
        }
    }
    return std::nullopt;
}

[[nodiscard]] inline std::vector<goaway_info> goaway_frames(std::string_view frames) {
    std::vector<goaway_info> found;
    while (const auto frame = next_goaway(frames)) {
        found.push_back(*frame);
    }
    return found;
}

// Last stream ids of NO_ERROR GOAWAY frames; any other error reports 0xffffffff.
[[nodiscard]] inline std::vector<std::uint32_t> goaway_last_stream_ids(std::span<const owned_frame> frames) {
    std::vector<std::uint32_t> ids;
    for (const auto& frame : frames) {
        if (frame.is(http2_frame_type::goaway)) {
            const bool no_error = read_u32(std::string_view(frame.payload_).substr(4)) == 0;
            ids.push_back(no_error ? read_u32(frame.payload_) & 0x7fffffffU : 0xffffffffU);
        }
    }
    return ids;
}

[[nodiscard]] inline std::string_view ping_payload(std::string_view frames) {
    while (const auto frame = next_frame(frames)) {
        if (frame->is(http2_frame_type::ping) && frame->header_.flags_ == 0) {
            return frame->payload_;
        }
    }
    return {};
}

[[nodiscard]] inline std::string encode_headers(std::initializer_list<std::pair<std::string_view, std::string_view>> fields) {
    std::string block;
    for (const auto& [name, value] : fields) {
        hpack_encoder::encode_header(block, name, value);
    }
    return block;
}

inline void append_request_fields(std::string& block, std::string_view method, std::string_view path) {
    hpack_encoder::encode_header(block, ":method", method);
    hpack_encoder::encode_header(block, ":scheme", "https");
    hpack_encoder::encode_header(block, ":authority", "example.test");
    hpack_encoder::encode_header(block, ":path", path);
}

[[nodiscard]] inline std::string request_block(std::string_view method, std::string_view path, std::initializer_list<std::pair<std::string_view, std::string_view>> extra = {}) {
    std::string block;
    append_request_fields(block, method, path);
    for (const auto& [name, value] : extra) {
        hpack_encoder::encode_header(block, name, value);
    }
    return block;
}

[[nodiscard]] inline std::string status_block(std::string_view status, std::initializer_list<std::pair<std::string_view, std::string_view>> extra = {}) {
    std::string block;
    hpack_encoder::encode_header(block, ":status", status);
    for (const auto& [name, value] : extra) {
        hpack_encoder::encode_header(block, name, value);
    }
    return block;
}

[[nodiscard]] inline std::string connect_block(std::string_view protocol = {}) {
    if (protocol.empty()) {
        return encode_headers({{":method", "CONNECT"}, {":authority", "example.test:443"}});
    }
    if (protocol == "websocket") {
        return encode_headers({{":method", "CONNECT"}, {":protocol", protocol}, {":scheme", "https"}, {":authority", "proxy.test"}, {":path", "/chat"}, {"sec-websocket-version", "13"}});
    }
    return encode_headers({{":method", "CONNECT"}, {":protocol", protocol}, {":scheme", "https"}, {":authority", "proxy.test"}, {":path", "/.well-known/masque/udp/192.0.2.6/443/"}, {"capsule-protocol", "?1"}});
}

[[nodiscard]] inline std::string connect_block(std::string_view authority, std::string_view protocol, std::string_view path, std::initializer_list<std::pair<std::string_view, std::string_view>> extra = {}) {
    auto block = encode_headers({{":method", "CONNECT"}, {":protocol", protocol}, {":scheme", "https"}, {":authority", authority}, {":path", path}});
    for (const auto& [name, value] : extra) {
        hpack_encoder::encode_header(block, name, value);
    }
    return block;
}

inline void append_header_section(std::string& wire, http_stream_id stream_id, std::string_view block, bool end_stream, bool fragmented) {
    const auto flags = static_cast<std::uint8_t>(end_stream ? flag_end_stream : 0);
    if (!fragmented) {
        append_frame(wire, http2_frame_type::headers, static_cast<std::uint8_t>(flags | flag_end_headers), stream_id, block);
        return;
    }
    const auto split = block.size() / 2;
    append_frame(wire, http2_frame_type::headers, flags, stream_id, block.substr(0, split));
    append_frame(wire, http2_frame_type::continuation, flag_end_headers, stream_id, block.substr(split));
}

[[nodiscard]] inline std::string client_response_wire(std::string_view body, bool include_header = false, bool end_stream = true) {
    std::string block;
    hpack_encoder::encode_status(block, http_status::ok);
    if (include_header) {
        hpack_encoder::encode_header(block, "x-test", "value");
    }

    auto wire = settings_frame();
    append_frame(wire, http2_frame_type::headers, flag_end_headers, 1, block);
    append_frame(wire, http2_frame_type::data, end_stream ? flag_end_stream : 0, 1, body);
    return wire;
}

[[nodiscard]] inline std::string server_request_wire(std::string_view body, std::string_view method = "POST", std::string_view expectation = {}, bool end_stream = true) {
    auto block = request_block(method, "/upload");
    hpack_encoder::encode_header(block, "content-length", body.empty() ? "0" : "1");
    if (!expectation.empty()) {
        hpack_encoder::encode_header(block, "expect", expectation);
    }

    auto wire = client_preface();
    const auto head_flags = static_cast<std::uint8_t>(flag_end_headers | (end_stream && body.empty() ? flag_end_stream : 0));
    append_frame(wire, http2_frame_type::headers, head_flags, 1, block);
    if (!body.empty()) {
        append_frame(wire, http2_frame_type::data, end_stream ? flag_end_stream : 0, 1, body);
    }
    return wire;
}

inline void drain_events(http2_connection& connection) {
    while (connection.next_event()) {
    }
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

// Owned summary of drained HTTP/2 events for concise order & payload assertions.
// sequence_ codes: R=request_head, I=informational, H=response_head, D=body data,
// T=tunnel data, E=message_end, X=tunnel_end, C=stream_closed, G=goaway,
// U=unprocessed, P=push_promise, O=origin, A=altsvc, Y=priority_update.
struct http2_event_log final {
    struct response_record final {
        http_stream_id stream_id_{0};
        bool stream_ended_{false};
        http_client_response_head head_;
        std::optional<http_client_request_content_signal> signal_;
    };
    struct data_record final {
        http_stream_id stream_id_{0};
        http_stream_data_kind kind_{http_stream_data_kind::message};
        std::string text_;
    };
    struct end_record final {
        http_stream_id stream_id_{0};
        http_message_content_semantics semantics_{http_message_content_semantics::content};
        http_header_block trailers_;
    };

    std::vector<http_stream_request_head_event> requests_;
    std::vector<http_stream_informational_head_event> interims_;
    std::vector<response_record> responses_;
    std::vector<data_record> data_;
    std::vector<end_record> ends_;
    std::vector<http_stream_id> tunnel_ends_;
    std::vector<http2_event::stream_closed_type> closes_;
    std::vector<http2_goaway_event> goaways_;
    std::vector<http_stream_id> unprocessed_;
    std::vector<http2_push_promise_event> pushes_;
    std::vector<http_origin_advertisement> origins_;
    std::vector<http_alternative_service_advertisement> altsvc_;
    std::vector<http_priority_update> priorities_;
    std::optional<http_received_data_credit> held_credit_;
    std::string sequence_;

    void drain(http2_connection& connection, bool hold_credit = false) {
        while (auto event = connection.next_event()) {
            if (auto* req = event->request_head()) {
                requests_.push_back(std::move(*req));
                sequence_.push_back('R');
            } else if (auto* info = event->informational_head()) {
                interims_.push_back(std::move(*info));
                sequence_.push_back('I');
            } else if (auto* resp = event->response_head()) {
                responses_.push_back({resp->stream_id(), resp->stream_ended(), std::move(*resp).take_head(), resp->request_content_signal()});
                sequence_.push_back('H');
            } else if (auto* chunk = event->data()) {
                const auto kind = chunk->kind();
                data_.push_back({chunk->stream_id(), kind, std::string(chunk->text())});
                auto credit = std::move(*chunk).take_credit();
                if (hold_credit) {
                    if (held_credit_) {
                        held_credit_->merge(std::move(credit));
                    } else {
                        held_credit_.emplace(std::move(credit));
                    }
                }
                sequence_.push_back(kind == http_stream_data_kind::tunnel ? 'T' : 'D');
            } else if (auto* end = event->message_end()) {
                ends_.push_back({end->stream_id(), end->content_semantics(), std::move(*end).take_trailers()});
                sequence_.push_back('E');
            } else if (const auto* tunnel = event->tunnel_end()) {
                tunnel_ends_.push_back(tunnel->stream_id());
                sequence_.push_back('X');
            } else if (const auto* close = event->stream_closed()) {
                closes_.push_back(*close);
                sequence_.push_back('C');
            } else if (const auto* goaway = event->goaway()) {
                goaways_.push_back(*goaway);
                sequence_.push_back('G');
            } else if (const auto* unproc = event->request_unprocessed()) {
                unprocessed_.push_back(unproc->stream_id());
                sequence_.push_back('U');
            } else if (auto* push = event->push_promise()) {
                pushes_.push_back(std::move(*push));
                sequence_.push_back('P');
            } else if (auto* orig = event->origin_advertisement()) {
                origins_.push_back(std::move(*orig));
                sequence_.push_back('O');
            } else if (auto* alt = event->alternative_service_advertisement()) {
                altsvc_.push_back(std::move(*alt));
                sequence_.push_back('A');
            } else if (const auto* prio = event->priority_update()) {
                priorities_.push_back(*prio);
                sequence_.push_back('Y');
            }
        }
    }

    [[nodiscard]] std::string text(http_stream_id stream_id) const {
        std::string out;
        for (const auto& chunk : data_) {
            if (chunk.stream_id_ == stream_id) {
                out.append(chunk.text_);
            }
        }
        return out;
    }

    [[nodiscard]] bool ended(http_stream_id stream_id) const noexcept {
        return std::ranges::any_of(ends_, [&](const auto& e) {
            return e.stream_id_ == stream_id;
        });
    }
};

[[nodiscard]] inline http2_event_log drain_log(http2_connection& connection, bool hold_credit = false) {
    http2_event_log log;
    log.drain(connection, hold_credit);
    return log;
}

struct fed_log final {
    http2_feed_status status_{http2_feed_status::accepted};
    http2_event_log log_;
};

[[nodiscard]] inline http2_feed_status feed_wire(http2_connection& connection, std::string_view wire) {
    return connection.feed(wire);
}

[[nodiscard]] inline fed_log feed_and_log(http2_connection& connection, std::string_view wire, bool hold_credit = false) {
    fed_log result;
    result.status_ = connection.feed(wire);
    result.log_.drain(connection, hold_credit);
    return result;
}

[[nodiscard]] inline std::optional<std::string> request_header(const http_stream_request_head_event& head, std::string_view name) {
    const auto req = head.build_request();
    if (const auto value = req.header(name)) {
        return std::string(*value);
    }
    return std::nullopt;
}

template <std::ranges::input_range range_type>
[[nodiscard]] inline auto header_field_values(const range_type& fields, std::string_view name) {
    return fields | std::views::filter([name](const auto& field) {
        return field.name() == name;
    }) | std::views::transform([](const auto& field) {
        return field.value();
    });
}

template <typename value_type, typename error_type>
[[nodiscard]] bool rejected_with(const tl::expected<value_type, error_type>& result, error_type error) {
    return !result && result.error() == error;
}

inline void apply_peer_header_limit(http2_connection& connection, std::uint32_t limit) {
    ASSERT_EQ(feed_wire(connection, settings_frame(setting_payload(http2_setting_id::max_header_list_size, limit))), http2_feed_status::accepted);
    ASSERT_TRUE(connection.peer_settings().has_value());
    EXPECT_EQ(connection.peer_settings()->max_header_list_size_, limit);
    EXPECT_EQ(drain_output(connection), make_frame(http2_frame_type::settings, flag_ack, 0));
}

[[nodiscard]] inline http_submit_status submit_buffered_response(http2_connection& server, http_stream_id stream_id, const http_response& response) {
    const auto head = server.submit_response_head(stream_id, response);
    if (!head) {
        const auto error = head.error();
        if (error == http_response_head_error::closed) {
            return http_submit_status::closed;
        }
        if (error == http_response_head_error::invalid_message) {
            return http_submit_status::invalid_message;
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
    const auto head_flags = static_cast<std::uint8_t>(flag_end_headers | (body.empty() && trailer_name.empty() ? flag_end_stream : 0));
    append_frame(wire, http2_frame_type::headers, head_flags, stream_id, block);
    if (!body.empty()) {
        append_frame(wire, http2_frame_type::data, static_cast<std::uint8_t>(trailer_name.empty() ? flag_end_stream : 0), stream_id, body);
    }
    if (!trailer_name.empty()) {
        block.clear();
        hpack_encoder::encode_header(block, trailer_name, trailer_value);
        append_frame(wire, http2_frame_type::headers, flag_end_headers | flag_end_stream, stream_id, block);
    }
}

[[nodiscard]] inline http2_connection prepared_client(std::string_view method = "GET") {
    auto client = client_without_preface();
    (void)require_http2(client.submit_request_head(http_request_head_view{.method_ = method, .scheme_ = "https", .authority_ = "example.test", .target_ = "/"}));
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

#endif  // defined(RUVIA_ENABLE_HTTP2)
