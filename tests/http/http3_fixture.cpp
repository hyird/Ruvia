#if defined(RUVIA_ENABLE_HTTP3)

#include "http/http3_fixture.h"

#include <algorithm>
#include <array>
#include <stdexcept>

#include "ruvia/byte_view.h"
#include "ruvia/http_request.h"
#include "ruvia/quic_varint.h"

namespace ruvia::test::http3 {

bool acknowledge_http3(ruvia::http3_connection& source, const std::vector<http3_withheld_acknowledgement>& withheld) {
    for (const auto& acknowledgement : withheld) {
        if (source.acknowledge_output(acknowledgement.stream_id_, acknowledgement.bytes_) != ruvia::http3_transport_status::accepted) {
            return false;
        }
    }
    return true;
}

std::optional<std::string_view> find_http3_field(std::span<const http3_field_record> fields, std::string_view name) noexcept {
    for (const auto& field : fields) {
        if (field.name_ == name) {
            return field.value_;
        }
    }
    return std::nullopt;
}

void http3_event_log::operator()(const ruvia::http3_event& event) {
    if (const auto* request = event.request_head()) {
        record_request_head(*request);
    } else if (const auto* interim = event.informational_head()) {
        record_response_head(interim->stream_id(), interim->head(), false);
    } else if (const auto* head = event.response_head()) {
        record_response_head(head->stream_id(), head->head(), head->stream_ended());
        content_lengths_.emplace_back(head->stream_id(), head->head().content_length());
    } else if (const auto* body_event = event.data()) {
        body_.emplace_back(body_event->stream_id(), std::string(body_event->text()));
        if (sequence_.empty() || sequence_.back() != 'D') {
            sequence_.push_back('D');
        }
    } else if (const auto* end = event.message_end()) {
        http3_message_end_record record{end->stream_id(), {}};
        for (const auto& field : end->trailers()) {
            record.trailers_.push_back({std::string(field.name()), std::string(field.value())});
        }
        ends_.push_back(std::move(record));
        sequence_.push_back('E');
    } else if (const auto* tunnel = event.tunnel_end()) {
        tunnel_ends_.push_back(tunnel->stream_id());
        sequence_.push_back('E');
    } else if (const auto* close = event.stream_closed()) {
        closes_.push_back(*close);
        sequence_.push_back('C');
    } else if (const auto* goaway = event.goaway()) {
        goaways_.push_back(goaway->id());
        sequence_.push_back('G');
    } else if (const auto* action = event.transport_action()) {
        transport_actions_.push_back(*action);
        sequence_.push_back('T');
    } else if (const auto* unprocessed = event.request_unprocessed()) {
        unprocessed_.push_back(unprocessed->stream_id());
        sequence_.push_back('U');
    } else if (const auto* datagram = event.datagram()) {
        datagrams_.emplace_back(datagram->stream_id(), std::string(datagram->text()));
        sequence_.push_back('X');
    } else if (const auto* origins = event.origin_advertisement()) {
        std::vector<std::string> list;
        list.reserve(origins->origins_.size());
        for (const auto& origin : origins->origins_) {
            list.emplace_back(origin);
        }
        origins_.push_back(std::move(list));
        sequence_.push_back('O');
    }
}

void http3_event_log::record_request_head(const ruvia::http_stream_request_head_event& head) {
    http3_headers_record record{head.stream_id(), {}, head.stream_ended(), std::nullopt, head.early_data()};
    const auto pseudo = [&](std::string_view name, std::string_view value) {
        if (!value.empty()) {
            record.fields_.push_back({std::string(name), std::string(value)});
        }
    };
    pseudo(":method", head.method());
    pseudo(":scheme", head.scheme());
    pseudo(":authority", head.authority());
    pseudo(":path", head.path());
    pseudo(":protocol", head.protocol());
    const auto request = head.build_request();
    for (const auto& field : request.headers()) {
        record.fields_.push_back({std::string(field.name()), std::string(field.value())});
    }
    headers_.push_back(std::move(record));
    sequence_.push_back('H');
}

void http3_event_log::record_response_head(ruvia::http_stream_id stream_id, const ruvia::http_client_response_head& head, bool stream_ended) {
    http3_headers_record record{stream_id, {}, stream_ended, head.received_status(), false};
    for (const auto& field : head.headers()) {
        record.fields_.push_back({std::string(field.name()), std::string(field.value())});
    }
    headers_.push_back(std::move(record));
    sequence_.push_back('H');
}

std::string http3_event_log::data(ruvia::http_stream_id stream_id) const {
    std::string bytes;
    for (const auto& [id, chunk] : body_) {
        if (id == stream_id) {
            bytes += chunk;
        }
    }
    return bytes;
}

const http3_headers_record* http3_event_log::header(ruvia::http_stream_id stream_id) const noexcept {
    for (const auto& record : headers_) {
        if (record.stream_id_ == stream_id) {
            return &record;
        }
    }
    return nullptr;
}

const http3_message_end_record* http3_event_log::end(ruvia::http_stream_id stream_id) const noexcept {
    for (const auto& record : ends_) {
        if (record.stream_id_ == stream_id) {
            return &record;
        }
    }
    return nullptr;
}

bool http3_event_log::ended(ruvia::http_stream_id stream_id) const noexcept {
    return end(stream_id) != nullptr;
}

bool http3_event_log::tunnel_ended(ruvia::http_stream_id stream_id) const noexcept {
    return std::ranges::find(tunnel_ends_, stream_id) != tunnel_ends_.end();
}

bool http3_event_log::names_message(ruvia::http_stream_id stream_id) const noexcept {
    return header(stream_id) != nullptr ||
        std::ranges::any_of(body_, [&](const auto& chunk) {
        return chunk.first == stream_id;
    }) ||
        ended(stream_id) || tunnel_ended(stream_id);
}

void http3_event_log::clear() {
    *this = http3_event_log{};
}

void drain_events(ruvia::http3_connection& connection, http3_event_log& log) {
    while (auto event = connection.next_event()) {
        log(*event);
    }
}

void drain_events(ruvia::http3_connection& connection) {
    while (connection.next_event()) {
    }
}

http3_peers::http3_peers(const ruvia::http3_server_options& server_options, const ruvia::http3_client_options& client_options, control_streams streams) :
    http3_peers(ruvia::http3_connection::server(server_options), ruvia::http3_connection::client(client_options), streams) {}

http3_peers::http3_peers(ruvia::http3_connection server, ruvia::http3_connection client, control_streams streams) :
    client_(std::move(client)),
    server_(std::move(server)) {
    if (streams == control_streams::bound) {
        bind();
    }
}

void http3_peers::bind() {
    if (client_.bind_control_streams(2, 6, 10) != ruvia::http3_transport_status::accepted || server_.bind_control_streams(3, 7, 11) != ruvia::http3_transport_status::accepted) {
        throw std::runtime_error("failed to bind HTTP/3 test control streams");
    }
}

bool http3_peers::exchange_settings() {
    http3_event_log sink;
    return to_client(sink) && to_server(sink);
}

bool http3_peers::send_request(ruvia::http_stream_id stream_id, ruvia::http_request_head_view head, bool end_stream, http3_event_log& server_log) {
    if (!end_stream && head.content_.without_content() != nullptr) {
        head.content_ = ruvia::http_request_content_plan::streaming();
    }
    return client_.submit_request_head(stream_id, head) == ruvia::http_submit_status::accepted && to_server(server_log);
}

std::optional<ruvia::http_stream_request_head_event> http3_peers::deliver_request_head(ruvia::http_stream_id stream_id, ruvia::http_request_head_view head) {
    if (client_.submit_request_head(stream_id, head) != ruvia::http_submit_status::accepted) {
        return std::nullopt;
    }
    std::optional<ruvia::http_stream_request_head_event> captured;
    if (!to_server([&](ruvia::http3_event& event) {
        if (auto* received = event.request_head()) {
            captured.emplace(std::move(*received));
        }
    })) {
        return std::nullopt;
    }
    return captured;
}

void http3_credit_sink::record(void* context, ruvia::http_stream_id stream_id, std::size_t bytes) noexcept {
    static_cast<http3_credit_sink*>(context)->returned_.emplace_back(stream_id, bytes);
}

std::size_t http3_credit_sink::total(ruvia::http_stream_id stream_id) const noexcept {
    std::size_t bytes = 0;
    for (const auto& [id, count] : returned_) {
        bytes += id == stream_id ? count : 0;
    }
    return bytes;
}

void http3_observation::frame(void* context, const ruvia::http3_frame_metadata& metadata) noexcept {
    static_cast<http3_observation*>(context)->frames_.push_back(metadata);
}

void http3_observation::field(void* context, const ruvia::http3_field_metadata& metadata) noexcept {
    auto& self = *static_cast<http3_observation*>(context);
    self.fields_.push_back({metadata.stream_id_, metadata.section_, metadata.field_index_, metadata.phase_, std::string(metadata.name_), std::string(metadata.value_)});
}

void append_qpack_integer(std::string& bytes, std::size_t value, unsigned prefix_bits, unsigned tag) {
    const auto mask = (1u << prefix_bits) - 1;
    if (value < mask) {
        bytes.push_back(static_cast<char>(tag | static_cast<unsigned>(value)));
        return;
    }
    bytes.push_back(static_cast<char>(tag | mask));
    value -= mask;
    while (value >= 128) {
        bytes.push_back(static_cast<char>((value & 127) | 128));
        value >>= 7;
    }
    bytes.push_back(static_cast<char>(value));
}

void append_quic_varint(std::string& bytes, std::uint64_t value) {
    std::array<std::byte, 8> encoded{};
    const auto size = ruvia::encode_quic_varint(encoded, value);
    if (!size) {
        throw std::logic_error("invalid test QUIC variable-length integer");
    }
    bytes.append(ruvia::as_chars(ruvia::byte_view(encoded).first(*size)));
}

void append_http3_wire_frame(std::string& bytes, std::uint64_t type, std::string_view payload) {
    append_quic_varint(bytes, type);
    append_quic_varint(bytes, payload.size());
    bytes.append(payload);
}

void append_http3_wire_headers(std::string& bytes, std::span<const http3_wire_field> fields) {
    std::string section(2, '\0');
    for (const auto& field : fields) {
        append_qpack_integer(section, field.name_.size(), 3, 0x20);
        section.append(field.name_);
        append_qpack_integer(section, field.value_.size(), 7, 0);
        section.append(field.value_);
    }
    append_http3_wire_frame(bytes, 1, section);
}

void append_http3_wire_headers(std::string& bytes, std::initializer_list<http3_wire_field> fields) {
    append_http3_wire_headers(bytes, std::span(fields.begin(), fields.size()));
}

std::string wire_headers(std::span<const http3_wire_field> fields) {
    std::string bytes;
    append_http3_wire_headers(bytes, fields);
    return bytes;
}

std::string wire_headers(std::initializer_list<http3_wire_field> fields) {
    return wire_headers(std::span(fields.begin(), fields.size()));
}

std::string wire_data(std::string_view payload) {
    std::string bytes;
    append_http3_wire_frame(bytes, 0, payload);
    return bytes;
}

std::string wire_goaway(std::uint64_t id) {
    std::string payload;
    append_quic_varint(payload, id);
    std::string frame;
    append_http3_wire_frame(frame, 0x7, payload);
    return frame;
}

ruvia::http3_transport_result receive_http3_wire(ruvia::http3_connection& receiver, ruvia::http_stream_id stream_id, std::string_view bytes, bool fin, std::uint64_t& timestamp, http3_event_log& log) {
    const auto result = receiver.read_stream(stream_id, ruvia::as_bytes(bytes), fin ? ruvia::http_stream_end::end_stream : ruvia::http_stream_end::keep_open, timestamp++);
    drain_events(receiver, log);
    return result;
}

ruvia::http3_transport_result receive_http3_wire_response(http3_peers& peers, ruvia::http_stream_id stream_id, std::string_view bytes, bool fin, http3_event_log& log) {
    return receive_http3_wire(peers.client_, stream_id, bytes, fin, peers.timestamp_, log);
}

bool has_local_action(const http3_event_log& log, ruvia::http_stream_id stream_id, ruvia::http3_error_code error, ruvia::http3_transport_action action) {
    return std::ranges::any_of(log.transport_actions_, [&](const auto& event) {
        return event.stream_id() == stream_id && event.origin() == ruvia::http3_transport_action_origin::local && event.error() == error && event.action() == action;
    });
}

bool has_local_reset_pair(const http3_event_log& log, ruvia::http_stream_id stream_id, ruvia::http3_error_code error) {
    return has_local_action(log, stream_id, error, ruvia::http3_transport_action::stop_sending) && has_local_action(log, stream_id, error, ruvia::http3_transport_action::reset_stream);
}

bool has_local_message_error(const http3_event_log& log, ruvia::http_stream_id stream_id, bool fin) {
    constexpr auto error = ruvia::http3_error_code::message_error;
    return has_local_action(log, stream_id, error, ruvia::http3_transport_action::reset_stream) &&
        has_local_action(log, stream_id, error, ruvia::http3_transport_action::stop_sending) == !fin;
}

bool rejected_http3_message(const ruvia::http3_transport_result& result, const ruvia::http3_connection& connection, const http3_event_log& log, ruvia::http_stream_id stream_id, bool fin) {
    return (result.status_ == ruvia::http3_transport_status::protocol_error && result.error_code_ == ruvia::http3_error_code::message_error && connection.connection_error() == ruvia::http3_error_code::message_error) || (result.status_ == ruvia::http3_transport_status::accepted && has_local_message_error(log, stream_id, fin));
}

bool has_local_cancel(const http3_event_log& log, ruvia::http_stream_id stream_id, ruvia::http3_transport_action action) {
    return has_local_action(log, stream_id, ruvia::http3_error_code::request_cancelled, action);
}

tl::expected<ruvia::http_buffered_response_write_plan, ruvia::http_response_head_error> submit_no_content_response(ruvia::http3_connection& connection, ruvia::http_stream_id stream_id) {
    ruvia::http_response response;
    response.status(ruvia::http_status::no_content);
    response.header("Server", "ruvia");
    return connection.submit_response_head(stream_id, response);
}

bool submit_buffered_response(ruvia::http3_connection& server, ruvia::http_stream_id stream_id, const ruvia::http_response& response, std::optional<std::time_t> now) {
    const auto plan = server.submit_response_head(stream_id, response, now);
    if (!plan) {
        return false;
    }
    if (plan->send_body()) {
        const auto data = server.submit_data(stream_id, response.body());
        if (data.status_ != ruvia::http_data_submit_status::complete || data.consumed_bytes_ != response.body().size()) {
            return false;
        }
        return server.finish_stream(stream_id) == ruvia::http_finish_status::accepted;
    }
    return true;
}

received_request receive_request(http3_peers& peers, std::span<const http3_wire_field> fields, bool stream_ended, ruvia::http_stream_id stream_id) {
    const auto wire = wire_headers(fields);
    received_request received;
    received.fin_ = stream_ended;
    received.result_ = peers.server_.read_stream(stream_id, ruvia::as_bytes(wire), stream_ended ? ruvia::http_stream_end::end_stream : ruvia::http_stream_end::keep_open, peers.timestamp_++);
    while (auto event = peers.server_.next_event()) {
        received.log_(*event);
        if (auto* head = event->request_head()) {
            received.head_.emplace(std::move(*head));
        }
    }
    return received;
}

bool rejected(const received_request& received, const ruvia::http3_connection& server, ruvia::http_stream_id stream_id) {
    return !received.head_.has_value() && !received.log_.names_message(stream_id) && rejected_http3_message(received.result_, server, received.log_, stream_id, received.fin_);
}

}  // namespace ruvia::test::http3

#endif  // defined(RUVIA_ENABLE_HTTP3)
