// In-memory HTTP/3 peer pair for codec tests. QUIC is replaced by an ordered,
// lossless byte relay: every stream byte one codec emits is delivered to its
// peer in order and, unless the test withholds it, acknowledged immediately.

#include "ruvia/http3_connection.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>
#include <ngtcp2/ngtcp2.h>

#include "content_decoding_fixture.h"
#include "ruvia/http3_quic_connection.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/websocket_handshake.h"

#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#include "ruvia/http2_hpack.h"
#endif

namespace {

// Stream data delivered to the peer whose QUIC acknowledgement has not been
// reported back to the sending codec yet.
struct http3_withheld_acknowledgement final {
    ruvia::http_stream_id stream_id_{0};
    std::size_t bytes_{0};
};

[[nodiscard]] inline std::span<const std::byte> http3_bytes(std::string_view text) noexcept {
    return std::as_bytes(std::span<const char>(text.data(), text.size()));
}

// Delivers everything `source` can currently send to `destination` and hands
// each decoded event to `consume` as a mutable lvalue, so a consumer may move
// it out. Input bytes are scrubbed after each delivery: a consumer must not
// retain borrowed DATA views. Returns false on any codec failure or when the
// source never runs dry within the iteration bound.
// `withheld_fin`, when provided, records one FIN for later delivery, while
// any accompanying bytes are delivered normally.
template <typename event_consumer_type>
[[nodiscard]] bool relay_http3(ruvia::http3_connection& source, ruvia::http3_connection& destination, event_consumer_type&& consume, std::uint64_t& timestamp, std::vector<http3_withheld_acknowledgement>* withheld = nullptr, std::size_t max_output_bytes = 64 * 1024, std::optional<ruvia::http_stream_id>* withheld_fin = nullptr) {
    constexpr int max_outputs = 4096;
    ruvia::http3_stream_output output;
    std::vector<std::byte> input;
    for (int iteration = 0; iteration < max_outputs; ++iteration) {
        const auto produced = source.peek_output(max_output_bytes, output);
        if (produced.status_ == ruvia::http3_transport_status::would_block) {
            return true;
        }
        const auto output_size = output.byte_size();
        if (produced.status_ != ruvia::http3_transport_status::accepted || source.commit_output(output.stream_id_, output_size) != ruvia::http3_transport_status::accepted) {
            return false;
        }
        const bool defer_fin = output.fin_ && withheld_fin != nullptr;
        if (defer_fin) {
            if (withheld_fin->has_value()) {
                return false;
            }
            withheld_fin->emplace(output.stream_id_);
            if (output_size == 0) {
                continue;
            }
        }
        input.clear();
        input.reserve(output_size);
        for (std::size_t index = 0; index < output.buffer_count_; ++index) {
            input.insert(input.end(), output.buffers_[index].begin(), output.buffers_[index].end());
        }
        const auto received = destination.read_stream(output.stream_id_, input, output.fin_ && !defer_fin ? ruvia::http_stream_end::end_stream : ruvia::http_stream_end::keep_open, timestamp++);
        if (received.status_ != ruvia::http3_transport_status::accepted) {
            return false;
        }
        while (auto event = destination.next_event()) {
            consume(*event);
        }
        std::fill(input.begin(), input.end(), std::byte{0});
        if (output_size == 0) {
            continue;
        }
        if (withheld != nullptr) {
            withheld->push_back({output.stream_id_, output_size});
        } else if (source.acknowledge_output(output.stream_id_, output_size) != ruvia::http3_transport_status::accepted) {
            return false;
        }
    }
    return false;
}

[[nodiscard]] inline bool acknowledge_http3(ruvia::http3_connection& source, const std::vector<http3_withheld_acknowledgement>& withheld) {
    for (const auto& acknowledgement : withheld) {
        if (source.acknowledge_output(acknowledgement.stream_id_, acknowledgement.bytes_) != ruvia::http3_transport_status::accepted) {
            return false;
        }
    }
    return true;
}

struct http3_field_record final {
    std::string name_;
    std::string value_;
};

[[nodiscard]] inline std::optional<std::string_view> find_http3_field(std::span<const http3_field_record> fields, std::string_view name) noexcept {
    for (const auto& field : fields) {
        if (field.name_ == name) {
            return field.value_;
        }
    }
    return std::nullopt;
}

// A received head. A server's request head lists the pseudo-header fields
// the validated head reports, then the fields of the request it builds (so
// Host follows from :authority and Cookie crumbs are joined). A client's
// response head carries its status and no :status field.
struct http3_headers_record final {
    [[nodiscard]] std::optional<std::string_view> field(std::string_view name) const noexcept {
        return find_http3_field(fields_, name);
    }

    ruvia::http_stream_id stream_id_{0};
    std::vector<http3_field_record> fields_;
    bool stream_ended_{false};
    std::optional<ruvia::http_received_status> status_;
    bool early_data_{false};
};

// A message end and the trailer section that preceded it (empty for none).
struct http3_message_end_record final {
    [[nodiscard]] std::optional<std::string_view> field(std::string_view name) const noexcept {
        return find_http3_field(trailers_, name);
    }

    ruvia::http_stream_id stream_id_{0};
    std::vector<http3_field_record> trailers_;
};

// Owned copy of every event a codec published, in arrival order. sequence_
// records one letter per event kind (H head, D data, E message end, C stream
// close, G goaway, T transport action, U request unprocessed, O origin
// advertisement, X datagram) with consecutive DATA events collapsed, so
// tests can assert frame order independent of chunking.
class http3_event_log final {
public:
    void operator()(const ruvia::http3_event& event) {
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

    void record_request_head(const ruvia::http_stream_request_head_event& head) {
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

    void record_response_head(ruvia::http_stream_id stream_id, const ruvia::http_client_response_head& head, bool stream_ended) {
        http3_headers_record record{stream_id, {}, stream_ended, head.received_status(), false};
        for (const auto& field : head.headers()) {
            record.fields_.push_back({std::string(field.name()), std::string(field.value())});
        }
        headers_.push_back(std::move(record));
        sequence_.push_back('H');
    }

    [[nodiscard]] std::string data(ruvia::http_stream_id stream_id) const {
        std::string bytes;
        for (const auto& [id, chunk] : body_) {
            if (id == stream_id) {
                bytes += chunk;
            }
        }
        return bytes;
    }

    [[nodiscard]] const http3_message_end_record* end(ruvia::http_stream_id stream_id) const noexcept {
        for (const auto& record : ends_) {
            if (record.stream_id_ == stream_id) {
                return &record;
            }
        }
        return nullptr;
    }

    [[nodiscard]] bool ended(ruvia::http_stream_id stream_id) const noexcept {
        return end(stream_id) != nullptr;
    }

    [[nodiscard]] bool tunnel_ended(ruvia::http_stream_id stream_id) const noexcept {
        return std::ranges::find(tunnel_ends_, stream_id) != tunnel_ends_.end();
    }

    // Any event that names `stream_id`, other than transport actions.
    [[nodiscard]] bool names_message(ruvia::http_stream_id stream_id) const noexcept {
        return std::ranges::any_of(headers_,
                   [&](const auto& record) {
            return record.stream_id_ == stream_id;
        }) ||
            std::ranges::any_of(body_,
                [&](const auto& chunk) {
            return chunk.first == stream_id;
        }) ||
            ended(stream_id) ||
            tunnel_ended(stream_id);
    }

    void clear() {
        *this = http3_event_log{};
    }

    std::vector<http3_headers_record> headers_;
    std::vector<std::pair<ruvia::http_stream_id, std::string>> body_;
    std::vector<std::pair<ruvia::http_stream_id, std::optional<std::uint64_t>>> content_lengths_;
    std::vector<http3_message_end_record> ends_;
    std::vector<ruvia::http_stream_id> tunnel_ends_;
    std::vector<ruvia::http_stream_closed_event> closes_;
    std::vector<std::optional<ruvia::http_stream_id>> goaways_;
    std::vector<ruvia::http3_transport_action_event> transport_actions_;
    std::vector<ruvia::http_stream_id> unprocessed_;
    std::vector<std::pair<ruvia::http_stream_id, std::string>> datagrams_;
    std::vector<std::vector<std::string>> origins_;
    std::string sequence_;
};

// A client and a server codec with their control and QPACK streams bound to
// the identifiers QUIC would open first for each role (RFC 9000 §2.1).
class http3_peers final {
public:
    explicit http3_peers(ruvia::http3_server_options server_options = {}, ruvia::http3_client_options client_options = {}) :
        client_(ruvia::http3_connection::client(client_options)),
        server_(ruvia::http3_connection::server(server_options)) {}

    [[nodiscard]] bool bind() {
        return client_.bind_control_streams(2, 6, 10) == ruvia::http3_transport_status::accepted && server_.bind_control_streams(3, 7, 11) == ruvia::http3_transport_status::accepted;
    }

    template <typename event_consumer_type>
    [[nodiscard]] bool to_server(event_consumer_type&& consume) {
        return relay_http3(client_, server_, std::forward<event_consumer_type>(consume), timestamp_);
    }

    template <typename event_consumer_type>
    [[nodiscard]] bool to_client(event_consumer_type&& consume, std::vector<http3_withheld_acknowledgement>* withheld = nullptr) {
        return relay_http3(server_, client_, std::forward<event_consumer_type>(consume), timestamp_, withheld);
    }

    // Submits a request head on `stream_id` and delivers it to the server.
    [[nodiscard]] bool send_request(ruvia::http_stream_id stream_id, ruvia::http_request_head_view head, bool end_stream, http3_event_log& server_log) {
        if (!end_stream && head.content_.without_content() != nullptr) {
            head.content_ = ruvia::http_request_content_plan::streaming();
        }
        return client_.submit_request_head(stream_id, head) == ruvia::http_submit_status::accepted && to_server(server_log);
    }

    ruvia::http3_connection client_;
    ruvia::http3_connection server_;
    std::uint64_t timestamp_{1};
};

// Raw HTTP/3 request and response stream bytes for codec tests that must
// reach the receiving codec with field sections its peer API never sends.

// RFC 9204 §4.1.1 prefixed integer.
inline void append_qpack_integer(std::string& bytes, std::size_t value, unsigned prefix_bits, unsigned tag) {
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

// RFC 9000 §16 variable-length integer.
inline void append_quic_varint(std::string& bytes, std::uint64_t value) {
    if (value < 64) {
        bytes.push_back(static_cast<char>(value));
    } else if (value < 16384) {
        bytes.push_back(static_cast<char>(0x40 | (value >> 8)));
        bytes.push_back(static_cast<char>(value & 255));
    } else if (value < (std::uint64_t{1} << 30)) {
        bytes.push_back(static_cast<char>(0x80 | (value >> 24)));
        bytes.push_back(static_cast<char>((value >> 16) & 255));
        bytes.push_back(static_cast<char>((value >> 8) & 255));
        bytes.push_back(static_cast<char>(value & 255));
    } else {
        bytes.push_back(static_cast<char>(0xc0 | (value >> 56)));
        for (int shift = 48; shift >= 0; shift -= 8) {
            bytes.push_back(static_cast<char>((value >> shift) & 255));
        }
    }
}

inline void append_http3_wire_frame(std::string& bytes, std::uint64_t type, std::string_view payload) {
    append_quic_varint(bytes, type);
    append_quic_varint(bytes, payload.size());
    bytes.append(payload);
}

// One field line exactly as the wire carries it.
struct http3_wire_field final {
    std::string_view name_;
    std::string_view value_;
};

// RFC 9204 §4.5.6: literal names and values, without dynamic table
// references or Huffman coding, exercise the real decoder with arbitrary
// HTTP semantics.
inline void append_http3_wire_headers(std::string& bytes, std::span<const http3_wire_field> fields) {
    std::string section(2, '\0');  // Required Insert Count = 0; Delta Base = 0.
    for (const auto& field : fields) {
        append_qpack_integer(section, field.name_.size(), 3, 0x20);
        section.append(field.name_);
        append_qpack_integer(section, field.value_.size(), 7, 0);
        section.append(field.value_);
    }
    append_http3_wire_frame(bytes, 1, section);
}

inline void append_http3_wire_headers(std::string& bytes, std::initializer_list<http3_wire_field> fields) {
    append_http3_wire_headers(bytes, std::span(fields.begin(), fields.size()));
}

// Feeds raw stream bytes to `receiver` and logs the events they produced.
[[nodiscard]] inline ruvia::http3_transport_result receive_http3_wire(ruvia::http3_connection& receiver, ruvia::http_stream_id stream_id, std::string_view bytes, bool fin, std::uint64_t& timestamp, http3_event_log& log) {
    const auto result = receiver.read_stream(stream_id, http3_bytes(bytes), fin ? ruvia::http_stream_end::end_stream : ruvia::http_stream_end::keep_open, timestamp++);
    while (auto event = receiver.next_event()) {
        log(*event);
    }
    return result;
}

[[nodiscard]] inline bool has_local_message_error(const http3_event_log& log, ruvia::http_stream_id stream_id) {
    bool stop_sending = false;
    bool reset_stream = false;
    for (const auto& action : log.transport_actions_) {
        if (action.stream_id() == stream_id && action.error() == ruvia::http3_error_code::message_error && action.origin() == ruvia::http3_transport_action_origin::local) {
            stop_sending = stop_sending || action.action() == ruvia::http3_transport_action::stop_sending;
            reset_stream = reset_stream || action.action() == ruvia::http3_transport_action::reset_stream;
        }
    }
    return stop_sending && reset_stream;
}

// A malformed message is answered with H3_MESSAGE_ERROR (RFC 9114 §4.1.2).
// nghttp3 read errors are connection-fatal: its documented API forbids
// further calls except destruction. Codec validation resets only the stream,
// with local STOP_SENDING and RESET_STREAM.
[[nodiscard]] inline bool rejected_http3_message(const ruvia::http3_transport_result& result, const ruvia::http3_connection& connection, const http3_event_log& log, ruvia::http_stream_id stream_id) {
    return (result.status_ == ruvia::http3_transport_status::protocol_error && result.error_code_ == ruvia::http3_error_code::message_error && connection.connection_error() == ruvia::http3_error_code::message_error) || (result.status_ == ruvia::http3_transport_status::accepted && has_local_message_error(log, stream_id));
}

}  // namespace

namespace {

template <typename bytes_type>
constexpr bool can_read_http3_stream = requires(ruvia::http3_connection& connection, bytes_type&& bytes) { connection.read_stream(0, std::forward<bytes_type>(bytes), ruvia::http_stream_end::keep_open, 0); };

template <typename connection_type>
constexpr bool can_read_http3_stream_braced_bytes = requires(connection_type& connection) { connection.read_stream(0, {std::byte{1}, std::byte{2}}, ruvia::http_stream_end::keep_open, 0); };

// Received DATA credit is linear.
static_assert(!std::is_copy_constructible_v<ruvia::http_received_data_credit>);
static_assert(!std::is_copy_assignable_v<ruvia::http_received_data_credit>);
static_assert(!std::is_move_assignable_v<ruvia::http_received_data_credit>);
static_assert(std::is_nothrow_move_constructible_v<ruvia::http_received_data_credit>);
static_assert(!std::is_default_constructible_v<ruvia::http_received_data_credit>);

static_assert(can_read_http3_stream<std::vector<std::byte>&>);
static_assert(can_read_http3_stream<const std::vector<std::byte>&>);
static_assert(can_read_http3_stream<std::byte (&)[3]>);
static_assert(can_read_http3_stream<std::span<const std::byte>>);
static_assert(can_read_http3_stream<ruvia::borrowed_span<std::byte>>);
static_assert(!can_read_http3_stream<std::vector<std::byte>>);
static_assert(!can_read_http3_stream<const std::vector<std::byte>>);
static_assert(!can_read_http3_stream<std::initializer_list<std::byte>>);
static_assert(!can_read_http3_stream<std::initializer_list<std::byte>&>);
static_assert(!can_read_http3_stream_braced_bytes<ruvia::http3_connection>);

template <typename bytes_type>
constexpr bool can_read_http3_datagram = requires(ruvia::http3_connection& connection, bytes_type&& bytes) { connection.read_datagram(std::forward<bytes_type>(bytes)); };

template <typename connection_type>
constexpr bool can_read_http3_datagram_on = requires(connection_type&& connection, ruvia::byte_view bytes) { std::forward<connection_type>(connection).read_datagram(bytes); };

template <typename connection_type>
constexpr bool can_read_http3_datagram_braced_bytes = requires(connection_type& connection) { connection.read_datagram({std::byte{1}, std::byte{2}}); };

static_assert(can_read_http3_datagram<std::vector<std::byte>&>);
static_assert(can_read_http3_datagram<const std::vector<std::byte>&>);
static_assert(can_read_http3_datagram<std::byte (&)[3]>);
static_assert(can_read_http3_datagram<std::span<const std::byte>>);
static_assert(can_read_http3_datagram<ruvia::borrowed_span<std::byte>>);
static_assert(can_read_http3_datagram_on<ruvia::http3_connection&>);
static_assert(!can_read_http3_datagram_on<ruvia::http3_connection>);
static_assert(!can_read_http3_datagram<std::vector<std::byte>>);
static_assert(!can_read_http3_datagram<const std::vector<std::byte>>);
static_assert(!can_read_http3_datagram<std::initializer_list<std::byte>>);
static_assert(!can_read_http3_datagram<std::initializer_list<std::byte>&>);
static_assert(!can_read_http3_datagram_braced_bytes<ruvia::http3_connection>);

template <typename bytes_type>
constexpr bool can_decode_quic_initial_packet = requires(bytes_type&& bytes) { ruvia::decode_quic_initial_packet(std::forward<bytes_type>(bytes)); };

static_assert(can_decode_quic_initial_packet<ruvia::byte_view>);
static_assert(can_decode_quic_initial_packet<std::vector<std::byte>&>);
static_assert(can_decode_quic_initial_packet<const std::array<std::byte, 1200>&>);
static_assert(!can_decode_quic_initial_packet<std::vector<std::byte>>);
static_assert(!can_decode_quic_initial_packet<const std::vector<std::byte>>);
static_assert(!can_decode_quic_initial_packet<std::initializer_list<std::byte>>);

constexpr ruvia::http_request_head_view get_request_head{.authority_ = "example.test", .target_ = "/resource"};

[[nodiscard]] auto submit_no_content_response(ruvia::http3_connection& connection, ruvia::http_stream_id stream_id) {
    ruvia::http_response response;
    response.status(ruvia::http_status::no_content);
    response.header("Server", "ruvia");
    return connection.submit_response_head(stream_id, response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response));
}

// RFC 9114 §8.1 reserves 0x1f * N + 0x21 for greasing; a receiver keeps the
// value and treats it as H3_NO_ERROR.
constexpr auto reserved_error = static_cast<ruvia::http3_error_code>(0x1f * 7 + 0x21);

}  // namespace

TEST(Ruvia, http3_transport_offsets_reject_unaccepted_bytes_without_losing_output) {
    http3_peers peers({.qpack_max_dtable_capacity_ = 0});
    ASSERT_TRUE(peers.bind());
    http3_event_log server;
    http3_event_log client;
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(peers.client_.submit_request_head(0, get_request_head), ruvia::http_submit_status::accepted);
    ruvia::http3_stream_output output;
    ASSERT_EQ(peers.client_.peek_output(1, output).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(output.stream_id_, 0U);
    ASSERT_EQ(output.byte_size(), 1U);
    ASSERT_FALSE(output.fin_);
    EXPECT_EQ(peers.client_.commit_output(4, 1), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(peers.client_.commit_output(0, 2), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(peers.client_.acknowledge_output(0, 1), ruvia::http3_transport_status::invalid_state);

    const auto first_byte = output.buffers_.front();
    ASSERT_EQ(peers.client_.commit_output(0, 1), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.read_stream(0, first_byte, ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
    EXPECT_EQ(peers.client_.commit_output(0, 1), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(peers.client_.acknowledge_output(0, 2), ruvia::http3_transport_status::invalid_state);
    ASSERT_EQ(peers.client_.acknowledge_output(0, 1), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_EQ(server.headers_.size(), 1U);
    EXPECT_EQ(server.headers_.front().field(":path"), "/resource");
    EXPECT_TRUE(server.ended(0));
}

TEST(Ruvia, http3_output_flushed_waits_for_data_and_reoffers_uncommitted_fin) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
    ASSERT_TRUE(peers.client_.output_flushed(0));
    ASSERT_EQ(peers.client_.submit_data(0, "content").status_, ruvia::http_data_submit_status::complete);
    EXPECT_FALSE(peers.client_.output_flushed(0));
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(0), "content");
    EXPECT_TRUE(peers.client_.output_flushed(0));

    ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
    EXPECT_FALSE(peers.client_.output_flushed(0));
    ruvia::http3_stream_output output;
    ASSERT_EQ(peers.client_.peek_output(0, output).status_, ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(output.fin_);
    ASSERT_EQ(output.stream_id_, 0U);
    ASSERT_EQ(output.byte_size(), 0U);
    EXPECT_FALSE(peers.client_.output_flushed(0));

    ASSERT_EQ(peers.client_.block_stream(0), ruvia::http3_transport_status::accepted);
    EXPECT_EQ(peers.client_.peek_output(0, output).status_, ruvia::http3_transport_status::would_block);
    ASSERT_EQ(peers.client_.unblock_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.ended(0));
    EXPECT_TRUE(peers.client_.output_flushed(0));
}

TEST(Ruvia, http3_pending_fins_survive_interleaved_credit_reset_and_retirement) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log server;
    auto& client = peers.client_;
    ruvia::http3_stream_output output;
    constexpr std::size_t stream_count = 12;
    constexpr ruvia::http_stream_id last = (stream_count - 1) * 4;
    for (ruvia::http_stream_id id = 0; id <= last; id += 4) {
        ASSERT_TRUE(peers.send_request(id, get_request_head, false, server));
        ASSERT_EQ(client.finish_stream(id), ruvia::http_finish_status::accepted);
        ASSERT_EQ(client.peek_output(0, output).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(output.stream_id_, id);
        ASSERT_TRUE(output.fin_);
        ASSERT_EQ(client.block_stream(id), ruvia::http3_transport_status::accepted);
    }
    EXPECT_EQ(client.peek_output(0, output).status_, ruvia::http3_transport_status::would_block);
    for (ruvia::http_stream_id id = 0; id <= last; id += 4) {
        ASSERT_EQ(client.unblock_stream(id), ruvia::http3_transport_status::accepted);
    }
    ASSERT_EQ(client.peek_output(0, output).status_, ruvia::http3_transport_status::accepted);
    const auto deferred = output.stream_id_;
    ASSERT_EQ(client.block_stream(deferred), ruvia::http3_transport_status::accepted);
    EXPECT_EQ(client.commit_output(deferred, 0), ruvia::http3_transport_status::invalid_state);

    const auto reset = deferred == 16 ? 20U : 16U;
    const auto retired = deferred == last ? last - 4 : last;
    ASSERT_EQ(client.shutdown_stream_write(reset), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(client.close_stream(retired, std::nullopt, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    for (ruvia::http_stream_id id = 0; id <= last; id += 4) {
        EXPECT_EQ(server.ended(id), id != deferred && id != reset && id != retired);
    }
    EXPECT_FALSE(client.output_flushed(deferred));
    ASSERT_EQ(client.unblock_stream(deferred), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.ended(deferred));
    EXPECT_TRUE(client.output_flushed(deferred));
    EXPECT_EQ(server.ends_.size(), stream_count - 2);
}

TEST(Ruvia, http3_critical_stream_termination_is_a_connection_error) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_TRUE(peers.server_.peer_settings());
    constexpr auto error = ruvia::http3_error_code::closed_critical_stream;
    EXPECT_EQ(peers.server_.shutdown_stream_read(2, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::protocol_error);
    EXPECT_EQ(peers.server_.connection_error(), error);
    EXPECT_FALSE(peers.server_.next_event());
    EXPECT_EQ(peers.client_.shutdown_stream_write(2, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::protocol_error);
    ruvia::http3_stream_output output;
    const auto result = peers.client_.peek_output(64, output);
    EXPECT_EQ(result.status_, ruvia::http3_transport_status::closed);
    EXPECT_EQ(result.error_code_, error);
}

TEST(Ruvia, http3_qpack_deferred_data_is_owned_when_direct_data_is_borrowed) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log server;
    http3_event_log client;
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_TRUE(peers.to_client(client));
    const auto upload = ruvia::http_request_head_view{
        .method_ = "POST",
        .authority_ = "qpack-deferred.example",
        .target_ = "/upload",
        .content_ = ruvia::http_request_content_plan::streaming(),
    };
    ASSERT_EQ(peers.client_.submit_request_head(0, upload), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_data(0, "deferred").status_, ruvia::http_data_submit_status::complete);

    // Deliver request-stream bytes ahead of the QPACK encoder stream. QUIC
    // orders bytes within a stream, but not relative to another stream.
    constexpr ruvia::http_stream_id client_encoder = 6;
    std::vector<std::byte> encoder_bytes;
    bool delivered_request = false;
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        ruvia::http3_stream_output output;
        const auto result = peers.client_.peek_output(1024, output);
        if (result.status_ == ruvia::http3_transport_status::would_block) {
            break;
        }
        ASSERT_EQ(result.status_, ruvia::http3_transport_status::accepted);
        const auto size = output.byte_size();
        ASSERT_EQ(peers.client_.commit_output(output.stream_id_, size), ruvia::http3_transport_status::accepted);
        std::vector<std::byte> bytes;
        for (const auto buffer : std::span(output.buffers_).first(output.buffer_count_)) {
            bytes.insert(bytes.end(), buffer.begin(), buffer.end());
        }
        if (output.stream_id_ == client_encoder) {
            encoder_bytes.insert(encoder_bytes.end(), bytes.begin(), bytes.end());
        } else {
            ASSERT_EQ(output.stream_id_, 0U);
            ASSERT_EQ(peers.server_.read_stream(0, bytes, ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
            delivered_request = true;
        }
        ASSERT_EQ(peers.client_.acknowledge_output(output.stream_id_, size), ruvia::http3_transport_status::accepted);
    }
    ASSERT_TRUE(delivered_request);
    ASSERT_FALSE(encoder_bytes.empty());
    ASSERT_FALSE(peers.server_.next_event());
    ASSERT_EQ(peers.server_.read_stream(client_encoder, encoder_bytes, ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
    std::string data;
    while (auto event = peers.server_.next_event()) {
        if (const auto* body = event->data()) {
            ASSERT_TRUE(body->owns_bytes());
            data.append(body->text());
        }
    }
    EXPECT_EQ(data, "deferred");

    ASSERT_EQ(peers.client_.submit_data(0, "direct", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
    ASSERT_TRUE(peers.to_server([&](const ruvia::http3_event& event) {
        if (const auto* body = event.data()) {
            EXPECT_FALSE(body->owns_bytes());
        }
        server(event);
    }));
    EXPECT_EQ(server.data(0), "direct");
    EXPECT_TRUE(server.ended(0));
}

TEST(Ruvia, http3_transport_feedback_blocks_and_resumes_request_output) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log received;
    ASSERT_TRUE(peers.to_server(received));
    ASSERT_TRUE(peers.to_client(received));
    ASSERT_EQ(peers.client_.submit_request_head(0, get_request_head), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.block_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_server(received));
    EXPECT_TRUE(received.headers_.empty());
    ASSERT_EQ(peers.client_.unblock_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_server(received));
    ASSERT_EQ(received.headers_.size(), std::size_t{1});
    EXPECT_EQ(received.headers_[0].stream_id_, 0);
    EXPECT_TRUE(received.ended(0));
}

TEST(Ruvia, http3_transport_feedback_preserves_direction_and_peer_error) {
    for (const bool receive_reset : {false, true}) {
        SCOPED_TRACE(receive_reset);
        http3_peers peers;
        ASSERT_TRUE(peers.bind());
        http3_event_log received;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, received));
        auto& connection = peers.client_;
        const auto status = receive_reset ? connection.shutdown_stream_read(0, ruvia::http3_error_code::request_cancelled) : connection.shutdown_stream_write(0, ruvia::http3_error_code::request_cancelled);
        ASSERT_EQ(status, ruvia::http3_transport_status::accepted);
        auto event = connection.next_event();
        ASSERT_TRUE(event.has_value());
        const auto* action = event->transport_action();
        ASSERT_NE(action, nullptr);
        EXPECT_EQ(action->origin(), ruvia::http3_transport_action_origin::peer);
        EXPECT_EQ(action->stream_id(), 0);
        EXPECT_EQ(action->error(), ruvia::http3_error_code::request_cancelled);
        EXPECT_EQ(action->action(), receive_reset ? ruvia::http3_transport_action::reset_stream : ruvia::http3_transport_action::stop_sending);
        if (receive_reset) {
            EXPECT_EQ(connection.finish_stream(0), ruvia::http_finish_status::accepted);
        } else {
            EXPECT_EQ(connection.finish_stream(0), ruvia::http_finish_status::closed);
            ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
            http3_event_log response;
            ASSERT_TRUE(peers.to_client(response));
            EXPECT_TRUE(response.ended(0));
        }
        ASSERT_EQ(connection.shutdown_stream_read(0), ruvia::http3_transport_status::accepted);
        EXPECT_FALSE(connection.next_event().has_value());
        EXPECT_EQ(connection.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    }
}

TEST(Ruvia, http3_nghttp3_client_server_exchange_headers_and_stream_end) {
    http3_peers peers;
    EXPECT_TRUE(peers.bind());

    const std::array fields{ruvia::http_header_view{"X-Empty", std::string_view{}}, ruvia::http_header_view{"x-literal", "one"}, ruvia::http_header_view{"X-Another-Field", "two"}};
    auto head = get_request_head;
    head.headers_ = fields;
    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, head, true, request));
    EXPECT_EQ(request.headers_.size(), std::size_t{1});
    if (request.headers_.size() != 1) {
        return;
    }
    EXPECT_EQ(request.headers_[0].stream_id_, ruvia::http_stream_id{0});
    // Four pseudo-fields, Host from :authority, and the submitted fields.
    EXPECT_EQ(request.headers_[0].fields_.size(), 5U + fields.size());
    EXPECT_TRUE(request.headers_[0].stream_ended_);
    EXPECT_TRUE(request.headers_[0].field(":path") == std::string_view("/resource"));
    EXPECT_TRUE(request.headers_[0].field("host") == std::string_view("example.test"));
    EXPECT_EQ(request.headers_[0].field("x-empty"), "");
    EXPECT_EQ(request.headers_[0].field("x-literal"), "one");
    EXPECT_EQ(request.headers_[0].field("x-another-field"), "two");
    EXPECT_TRUE(request.ended(0));
    // A message without a trailer section ends with an empty one.
    EXPECT_TRUE(request.end(0) != nullptr && request.end(0)->trailers_.empty());
    EXPECT_EQ(request.sequence_, std::string("HE"));

    EXPECT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
    http3_event_log response;
    EXPECT_TRUE(peers.to_client(response));
    EXPECT_EQ(response.headers_.size(), std::size_t{1});
    if (response.headers_.size() != 1) {
        return;
    }
    EXPECT_EQ(response.headers_[0].stream_id_, ruvia::http_stream_id{0});
    EXPECT_TRUE(response.headers_[0].field("server") == "ruvia");
    EXPECT_TRUE(response.headers_[0].stream_ended_);
    EXPECT_TRUE(response.headers_[0].status_ && response.headers_[0].status_->value() == 204);
    EXPECT_TRUE(response.ended(0));
    EXPECT_EQ(response.sequence_, std::string("HE"));
}

TEST(Ruvia, http3_no_content_response_completes_at_separate_fin) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log request;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
    ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());

    http3_event_log response;
    std::optional<ruvia::http_stream_id> withheld_fin;
    ASSERT_TRUE(relay_http3(peers.server_, peers.client_, response, peers.timestamp_, nullptr, 64 * 1024, &withheld_fin));
    ASSERT_EQ(withheld_fin, ruvia::http_stream_id{0});
    ASSERT_EQ(response.sequence_, "H");
    const auto& head = response.headers_.front();
    EXPECT_EQ(head.stream_id_, 0u);
    ASSERT_TRUE(head.status_.has_value());
    EXPECT_EQ(head.status_->status(), ruvia::http_status::no_content);
    EXPECT_FALSE(head.stream_ended_);

    ASSERT_EQ(receive_http3_wire(peers.client_, *withheld_fin, {}, true, peers.timestamp_, response).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(response.sequence_, "HE");
    EXPECT_EQ(response.ends_.front().stream_id_, 0u);
    ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);

    ASSERT_TRUE(peers.send_request(4, {.authority_ = "example.test", .target_ = "/next"}, true, request));
    ruvia::http_response next;
    next.body("next page");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, next);
    ASSERT_TRUE(peers.server_.submit_response_head(4, next, plan).has_value());
    ASSERT_EQ(peers.server_.submit_data(4, next.body()).consumed_bytes_, next.body().size());
    ASSERT_EQ(peers.server_.finish_stream(4), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(response));
    EXPECT_EQ(response.sequence_, "HEHDE");
    EXPECT_EQ(response.data(4), "next page");
    EXPECT_TRUE(response.ended(4));
}

namespace {

struct http3_credit_sink final {
    static void record(void* context, ruvia::http_stream_id stream_id, std::size_t bytes) noexcept {
        static_cast<http3_credit_sink*>(context)->returned_.emplace_back(stream_id, bytes);
    }
    [[nodiscard]] std::size_t total(ruvia::http_stream_id stream_id) const noexcept {
        std::size_t bytes = 0;
        for (const auto& [id, count] : returned_) {
            bytes += id == stream_id ? count : 0;
        }
        return bytes;
    }
    std::vector<std::pair<ruvia::http_stream_id, std::size_t>> returned_;
};

[[nodiscard]] bool submit_post(http3_peers& peers, ruvia::http_stream_id stream_id, std::string_view content) {
    return peers.client_.submit_request_head(stream_id, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::known_length(content.size())}) == ruvia::http_submit_status::accepted && peers.client_.submit_data(stream_id, content).consumed_bytes_ == content.size() && peers.client_.finish_stream(stream_id) == ruvia::http_finish_status::accepted;
}

}  // namespace

TEST(Ruvia, http3_received_data_credit_returns_once_when_released) {
    http3_credit_sink sink;
    http3_peers peers({.own_data_events_ = true, .received_data_credit_sink_ = &http3_credit_sink::record, .received_data_credit_context_ = &sink});
    ASSERT_TRUE(peers.bind());
    ASSERT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming()}) == ruvia::http_submit_status::accepted);
    std::vector<ruvia::http_stream_data_event> chunks;
    bool ended = false;
    for (const std::string_view chunk : {"abc", "de"}) {
        ASSERT_EQ(peers.client_.submit_data(0, chunk).consumed_bytes_, chunk.size());
        ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
            if (auto* data = event.data()) {
                chunks.push_back(std::move(*data));
            } else if (event.message_end()) {
                ended = true;
            }
        }));
    }
    EXPECT_FALSE(ended);
    ASSERT_EQ(peers.client_.finish_request(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
        if (const auto* end = event.message_end()) {
            EXPECT_EQ(end->stream_id(), 0u);
            EXPECT_TRUE(end->trailers().empty());
            ended = true;
        }
    }));
    EXPECT_TRUE(ended);
    std::vector<ruvia::http_received_data_credit> credits;
    std::string body;
    for (auto& chunk : chunks) {
        body.append(chunk.text());
        credits.push_back(std::move(chunk).take_credit());
        EXPECT_FALSE(std::move(chunk).take_credit().valid());
    }
    EXPECT_EQ(body, "abcde");
    ASSERT_EQ(credits.size(), std::size_t{2});
    EXPECT_TRUE(sink.returned_.empty());
    credits[0].merge(std::move(credits[1]));
    EXPECT_FALSE(credits[1].valid());
    EXPECT_TRUE(sink.returned_.empty());
    EXPECT_TRUE(ruvia::test::throws_on([&] {
        credits[0].merge(std::move(credits[1]));
    }));
    auto moved = std::move(credits[0]);
    EXPECT_FALSE(credits[0].valid());
    credits.clear();
    EXPECT_TRUE(sink.returned_.empty());
    {
        const auto released = std::move(moved);
    }
    ASSERT_EQ(sink.returned_.size(), std::size_t{1});
    EXPECT_EQ(sink.returned_[0], (std::pair<ruvia::http_stream_id, std::size_t>{0, 5}));
}

TEST(Ruvia, http3_peer_stop_during_delivery_follows_all_queued_owned_data) {
    http3_credit_sink sink;
    http3_peers peers({.own_data_events_ = true, .received_data_credit_sink_ = &http3_credit_sink::record, .received_data_credit_context_ = &sink});
    ASSERT_TRUE(peers.bind());
    http3_event_log log;
    ASSERT_TRUE(peers.send_request(0, {.method_ = "POST", .authority_ = "example.test"}, false, log));
    auto& server = peers.server_;
    std::string wire;
    append_http3_wire_frame(wire, 0, "one");
    append_http3_wire_frame(wire, 0, "two");
    append_http3_wire_frame(wire, 0, "three");
    ASSERT_EQ(server.read_stream(0, http3_bytes(wire), ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
    std::ranges::fill(wire, 'x');
    auto held = server.next_event();
    ASSERT_TRUE(held && held->data());
    EXPECT_EQ(held->data()->text(), "one");
    ASSERT_EQ(server.shutdown_stream_write(0, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
    for (const auto expected : {"two", "three"}) {
        const auto chunk = server.next_event();
        ASSERT_TRUE(chunk && chunk->data());
        EXPECT_EQ(chunk->data()->text(), expected);
    }
    EXPECT_EQ(sink.total(0), 8U);
    const auto stop = server.next_event();
    ASSERT_TRUE(stop && stop->transport_action());
    EXPECT_EQ(stop->transport_action()->action(), ruvia::http3_transport_action::stop_sending);
    EXPECT_EQ(stop->transport_action()->origin(), ruvia::http3_transport_action_origin::peer);
    EXPECT_FALSE(server.next_event());
    held.reset();
    EXPECT_EQ(sink.total(0), 11U);
}

TEST(Ruvia, http3_received_data_credits_of_different_streams_do_not_merge) {
    http3_credit_sink sink;
    std::optional<ruvia::http_received_data_credit> first;
    std::optional<ruvia::http_received_data_credit> second;
    {
        http3_peers peers({.received_data_credit_sink_ = &http3_credit_sink::record, .received_data_credit_context_ = &sink});
        ASSERT_TRUE(peers.bind());
        ASSERT_TRUE(submit_post(peers, 0, "ab"));
        ASSERT_TRUE(submit_post(peers, 4, "cde"));
        ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
            if (auto* data = event.data()) {
                (data->stream_id() == 0 ? first : second).emplace(std::move(*data).take_credit());
            }
        }));
        ASSERT_TRUE(first.has_value() && second.has_value());
        EXPECT_TRUE(ruvia::test::throws_on([&] {
            first->merge(std::move(*second));
        }));
        EXPECT_TRUE(first->valid() && second->valid());
        first.reset();
        EXPECT_EQ(sink.total(0), std::size_t{2});
        EXPECT_EQ(sink.total(4), std::size_t{0});
    }
    // A credit that outlives its codec returns nothing.
    second.reset();
    EXPECT_EQ(sink.total(4), std::size_t{0});
}

#if defined(RUVIA_ENABLE_HTTP2)
namespace {

// One server-side HTTP/2 POST carrying `body` in a single DATA frame; returns
// that DATA event's credit.
[[nodiscard]] ruvia::http_received_data_credit http2_data_credit(std::string_view body) {
    const auto append_frame = [](std::string& wire, ruvia::http2_frame_type type, std::uint8_t flags, std::uint32_t stream_id, std::string_view payload) {
        std::array<char, ruvia::http2_frame_header_bytes> header{};
        if (!ruvia::encode_http2_frame_header(ruvia::as_mutable_bytes(std::span(header)), static_cast<std::uint32_t>(payload.size()), type, flags, stream_id)) {
            throw std::logic_error("invalid test HTTP/2 frame");
        }
        wire.append(header.data(), header.size());
        wire.append(payload);
    };
    std::string block;
    ruvia::hpack_encoder::encode_header(block, ":method", "POST");
    ruvia::hpack_encoder::encode_header(block, ":scheme", "https");
    ruvia::hpack_encoder::encode_header(block, ":authority", "example.test");
    ruvia::hpack_encoder::encode_header(block, ":path", "/upload");
    std::string wire(ruvia::http2_client_preface);
    append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
    append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 1, block);
    append_frame(wire, ruvia::http2_frame_type::data, 0x1, 1, body);
    auto server = ruvia::http2_connection::server({});
    if (server.feed(wire) != ruvia::http2_feed_status::accepted) {
        throw std::logic_error("HTTP/2 test request was rejected");
    }
    while (auto event = server.next_event()) {
        if (auto* data = event->data()) {
            return std::move(*data).take_credit();
        }
    }
    throw std::logic_error("HTTP/2 test request carried no DATA");
}

}  // namespace

TEST(Ruvia, http_received_data_credits_of_different_protocols_do_not_merge) {
    auto h2_credit = http2_data_credit("xy");
    ASSERT_TRUE(h2_credit.valid());
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    ASSERT_TRUE(submit_post(peers, 0, "ab"));
    std::optional<ruvia::http_received_data_credit> h3_credit;
    ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
        if (auto* data = event.data()) {
            h3_credit.emplace(std::move(*data).take_credit());
        }
    }));
    ASSERT_TRUE(h3_credit && h3_credit->valid());
    EXPECT_THROW(h3_credit->merge(std::move(h2_credit)), std::logic_error);
    EXPECT_TRUE(h3_credit->valid() && h2_credit.valid());
}
#endif

TEST(Ruvia, http3_data_event_move_assignment_returns_the_target_credit) {
    http3_credit_sink sink;
    http3_peers peers({.own_data_events_ = true, .received_data_credit_sink_ = &http3_credit_sink::record, .received_data_credit_context_ = &sink});
    ASSERT_TRUE(peers.bind());
    ASSERT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming()}) == ruvia::http_submit_status::accepted);
    std::optional<ruvia::http_stream_data_event> retained;
    for (const std::string_view chunk : {"abc", "de"}) {
        ASSERT_EQ(peers.client_.submit_data(0, chunk).consumed_bytes_, chunk.size());
        ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
            if (auto* data = event.data()) {
                if (retained) {
                    *retained = std::move(*data);
                } else {
                    retained.emplace(std::move(*data));
                }
            }
        }));
    }
    ASSERT_TRUE(retained.has_value());
    EXPECT_EQ(retained->text(), "de");
    EXPECT_EQ(sink.total(0), std::size_t{3});
    retained.reset();
    EXPECT_EQ(sink.total(0), std::size_t{5});
}

TEST(Ruvia, http3_nghttp3_streaming_body_is_owned_until_acknowledged) {
    http3_peers peers({.own_data_events_ = true});
    EXPECT_TRUE(peers.bind());

    constexpr std::array fields{ruvia::http_header_view{"Content-Type", "application/octet-stream"}};
    EXPECT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .headers_ = fields, .content_ = ruvia::http_request_content_plan::known_length(3)}) == ruvia::http_submit_status::accepted);
    const auto submitted = peers.client_.submit_data(0, "abc");
    EXPECT_TRUE(submitted.status_ == ruvia::http_data_submit_status::complete);
    EXPECT_EQ(submitted.consumed_bytes_, std::size_t{3});
    EXPECT_TRUE(peers.client_.finish_stream(0) == ruvia::http_finish_status::accepted);

    // The relay scrubs every delivered input buffer, so owned DATA is the
    // only way the payload can still read "abc" after delivery.
    std::optional<ruvia::http_stream_data_event> retained;
    http3_event_log request;
    EXPECT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
        request(event);
        if (auto* data = event.data()) {
            retained.emplace(std::move(*data));
        }
    }));

    EXPECT_EQ(request.headers_.size(), std::size_t{1});
    EXPECT_TRUE(retained.has_value() && retained->stream_id() == 0 && retained->text() == "abc");
    EXPECT_EQ(request.data(0), std::string("abc"));
    EXPECT_TRUE(request.ended(0));
    EXPECT_EQ(request.sequence_, std::string("HDE"));
}

// A request stream that QUIC reports closed is published once, with the
// application error code only when the closure carried one.
TEST(Ruvia, http3_close_stream_publishes_stream_close_event) {
    http3_peers peers;
    EXPECT_TRUE(peers.bind());

    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));
    EXPECT_TRUE(peers.send_request(4, get_request_head, true, request));
    EXPECT_TRUE(request.ended(0) && request.ended(4));
    EXPECT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
    http3_event_log response;
    EXPECT_TRUE(peers.to_client(response));
    EXPECT_TRUE(response.ended(0));

    // Clean FIN+FIN retirement publishes no stream_closed event, matching HTTP/2.
    EXPECT_TRUE(peers.server_.close_stream(0, std::nullopt, std::nullopt) == ruvia::http3_transport_status::accepted);
    http3_event_log closed;
    while (auto event = peers.server_.next_event()) {
        closed(*event);
    }
    EXPECT_TRUE(closed.closes_.empty());

    // An abnormal close publishes stream_closed with its exact wire error code
    // (RFC 9114 §9) and initiating source.
    EXPECT_TRUE(peers.server_.close_stream(4, reserved_error, std::nullopt) == ruvia::http3_transport_status::accepted);
    closed.clear();
    while (auto event = peers.server_.next_event()) {
        closed(*event);
    }
    EXPECT_EQ(closed.closes_.size(), std::size_t{1});
    if (closed.closes_.size() == 1) {
        EXPECT_EQ(closed.closes_[0].stream_id(), ruvia::http_stream_id{4});
        EXPECT_EQ(closed.closes_[0].try_http3_error(), std::nullopt);
        EXPECT_EQ(closed.closes_[0].error_code(), std::uint64_t{0x1f * 7 + 0x21});
        EXPECT_EQ(closed.closes_[0].source(), ruvia::http_stream_close_source::peer);
    }
    EXPECT_EQ(closed.sequence_, std::string("C"));

    // A closed stream accepts no further response.
    EXPECT_FALSE(submit_no_content_response(peers.server_, 0).has_value());
}

TEST(Ruvia, http3_drain_and_request_submission_require_bound_control_streams) {
    http3_peers peers;
    EXPECT_EQ(peers.client_.begin_drain(), ruvia::http_submit_status::invalid_state);
    EXPECT_EQ(peers.server_.begin_drain(), ruvia::http_submit_status::invalid_state);
    EXPECT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::invalid_state);
    EXPECT_EQ(peers.client_.submit_request_head(0, get_request_head), ruvia::http_submit_status::invalid_state);
    ASSERT_TRUE(peers.bind());
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    EXPECT_TRUE(server.ended(0));
    EXPECT_EQ(peers.server_.begin_drain(), ruvia::http_submit_status::accepted);
    EXPECT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
}

// RFC 9114 §5.2 graceful shutdown: the notice still admits in-flight
// requests, the final GOAWAY names the first unprocessed request stream, and
// both server and client report symmetric drain_final() / drained() states.
TEST(Ruvia, http3_server_drain_sends_notice_then_final_goaway) {
    http3_peers peers;
    EXPECT_TRUE(peers.bind());

    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));
    EXPECT_TRUE(request.ended(0));

    EXPECT_FALSE(peers.server_.draining());
    EXPECT_FALSE(peers.server_.local_draining());
    EXPECT_FALSE(peers.server_.peer_draining());
    EXPECT_TRUE(peers.server_.begin_drain() == ruvia::http_submit_status::accepted);
    EXPECT_TRUE(peers.server_.draining());
    EXPECT_TRUE(peers.server_.local_draining());
    EXPECT_FALSE(peers.server_.peer_draining());
    EXPECT_FALSE(peers.server_.drain_final());
    EXPECT_FALSE(peers.server_.drained());
    http3_event_log client;
    EXPECT_TRUE(peers.to_client(client));
    // A received GOAWAY transitions the peer into peer_draining() and
    // drain_final(), matching HTTP/2.
    EXPECT_TRUE(peers.client_.draining());
    EXPECT_FALSE(peers.client_.local_draining());
    EXPECT_TRUE(peers.client_.peer_draining());
    EXPECT_TRUE(peers.client_.drain_final());
    EXPECT_FALSE(peers.client_.drained());
    // The shutdown notice leaves the already admitted stream 0 unaffected.
    EXPECT_EQ(client.goaways_.size(), std::size_t{1});
    EXPECT_TRUE(!client.goaways_.empty() && !client.goaways_[0].has_value());
    EXPECT_TRUE(client.unprocessed_.empty());
    EXPECT_EQ(peers.client_.submit_request_head(4, get_request_head), ruvia::http_submit_status::closed);

    EXPECT_TRUE(peers.server_.finish_drain() == ruvia::http_submit_status::accepted);
    EXPECT_TRUE(peers.server_.drain_final());
    EXPECT_FALSE(peers.server_.drained());
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.goaways_.size(), std::size_t{2});
    EXPECT_TRUE(client.goaways_.size() == 2 && client.goaways_[1] == std::optional<ruvia::http_stream_id>(4));
    EXPECT_TRUE(client.unprocessed_.empty());
    // Stream 0 was admitted before the final GOAWAY and remains open.
    EXPECT_FALSE(peers.server_.drained());

    EXPECT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.ended(0));
    EXPECT_FALSE(peers.server_.drained());

    EXPECT_TRUE(peers.server_.close_stream(0, std::nullopt, std::nullopt) == ruvia::http3_transport_status::accepted);
    while (auto event = peers.server_.next_event()) {
        (void)event;
    }
    EXPECT_TRUE(peers.server_.drained());
    EXPECT_TRUE(peers.client_.close_stream(0, std::nullopt, std::nullopt) == ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(peers.client_.drained());
    // A repeated final drain is idempotent.
    EXPECT_TRUE(peers.server_.finish_drain() == ruvia::http_submit_status::accepted);
    EXPECT_TRUE(peers.server_.drain_final());
}

TEST(Ruvia, http3_server_receiving_client_goaway_queues_final_goaway_and_stops_admitting_streams) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());

    http3_event_log server_events;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server_events));
    EXPECT_TRUE(server_events.ended(0));

    ruvia::http_response response;
    response.body("hello");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    ASSERT_TRUE(peers.server_.submit_response_head(0, response, plan).has_value());
    ASSERT_EQ(peers.server_.submit_data(0, "he").consumed_bytes_, 2U);
    http3_event_log client_events;
    ASSERT_TRUE(peers.to_client(client_events));
    ASSERT_EQ(client_events.sequence_, "HD");
    EXPECT_EQ(client_events.data(0), "he");

    // Client initiates graceful drain (GOAWAY push_id=0).
    ASSERT_EQ(peers.client_.begin_drain(), ruvia::http_submit_status::accepted);
    EXPECT_TRUE(peers.client_.local_draining());
    EXPECT_TRUE(peers.client_.drain_final());
    // No new requests once local drain begins, even before the server replies.
    ASSERT_EQ(peers.client_.submit_request_head(4, get_request_head), ruvia::http_submit_status::closed);
    ASSERT_TRUE(peers.to_server(server_events));
    EXPECT_EQ(server_events.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{0}));
    EXPECT_FALSE(server_events.names_message(4));

    EXPECT_FALSE(peers.server_.local_draining());
    EXPECT_TRUE(peers.server_.peer_draining());
    EXPECT_TRUE(peers.server_.drain_final());
    EXPECT_FALSE(peers.server_.drained());

    // Server automatically queued its directional final GOAWAY(4) without round-trip.
    ASSERT_TRUE(peers.to_client(client_events));
    ASSERT_EQ(client_events.goaways_.size(), std::size_t{1});
    EXPECT_EQ(client_events.goaways_[0], std::optional<ruvia::http_stream_id>(4));

    ASSERT_EQ(peers.server_.submit_data(0, "llo").consumed_bytes_, 3U);
    ASSERT_TRUE(peers.to_client(client_events));
    EXPECT_EQ(client_events.data(0), "hello");
    EXPECT_FALSE(client_events.ended(0));
    ASSERT_EQ(peers.server_.finish_stream(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(client_events));
    EXPECT_TRUE(client_events.ended(0));
    EXPECT_EQ(client_events.sequence_, "HDGDE");
    EXPECT_TRUE(client_events.unprocessed_.empty());
    EXPECT_FALSE(peers.client_.drained());
    ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(peers.client_.drained());
    EXPECT_EQ(peers.client_.submit_request_head(4, get_request_head), ruvia::http_submit_status::closed);
    ASSERT_EQ(peers.server_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    while (peers.server_.next_event()) {
    }
    EXPECT_TRUE(peers.server_.drained());
}

TEST(Ruvia, http3_client_goaway_preserves_decreasing_push_ids) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    server.clear();

    // A peer may tighten its push cutoff, using IDs that are not request
    // stream IDs. Only the maximum push ID is the shutdown notice.
    constexpr auto notice = (ruvia::http_stream_id{1} << 62) - 1;
    for (const auto push_id : {notice, notice - 1, notice - 3, ruvia::http_stream_id{0}}) {
        std::string payload;
        append_quic_varint(payload, push_id);
        std::string frame;
        append_http3_wire_frame(frame, 0x7, payload);
        ASSERT_EQ(receive_http3_wire(peers.server_, 2, frame, false, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
    }
    EXPECT_EQ(server.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{std::nullopt, notice - 1, notice - 3, 0}));
    EXPECT_EQ(server.sequence_, "GGGG");

    // Rejecting pushes does not cancel an accepted request, even at push ID 0.
    ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{4}));
    EXPECT_TRUE(client.ended(0));
}

TEST(Ruvia, http3_peer_termination_keeps_unknown_error_codes) {
    for (const bool receive_reset : {false, true}) {
        SCOPED_TRACE(receive_reset);
        http3_peers peers;
        ASSERT_TRUE(peers.bind());
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
        // The server sees the client's RESET_STREAM or STOP_SENDING.
        const auto status = receive_reset ? peers.server_.shutdown_stream_read(0, reserved_error) : peers.server_.shutdown_stream_write(0, reserved_error);
        ASSERT_EQ(status, ruvia::http3_transport_status::accepted);
        http3_event_log log;
        while (auto event = peers.server_.next_event()) {
            log(*event);
        }
        ASSERT_EQ(log.transport_actions_.size(), std::size_t{1});
        const auto& action = log.transport_actions_[0];
        EXPECT_EQ(action.stream_id(), 0U);
        EXPECT_EQ(action.origin(), ruvia::http3_transport_action_origin::peer);
        EXPECT_EQ(action.action(), receive_reset ? ruvia::http3_transport_action::reset_stream : ruvia::http3_transport_action::stop_sending);
        EXPECT_EQ(static_cast<std::uint64_t>(action.error()), std::uint64_t{0x1f * 7 + 0x21});
        EXPECT_EQ(peers.server_.close_stream(0, reserved_error, reserved_error), ruvia::http3_transport_status::accepted);
        log.clear();
        while (auto event = peers.server_.next_event()) {
            log(*event);
        }
        ASSERT_EQ(log.closes_.size(), std::size_t{1});
        EXPECT_EQ(log.closes_[0].try_http3_error(), std::nullopt);
        EXPECT_EQ(log.closes_[0].error_code(), std::uint64_t{0x1f * 7 + 0x21});
        EXPECT_EQ(log.closes_[0].source(), ruvia::http_stream_close_source::peer);
    }
}

namespace {

[[nodiscard]] bool has_local_cancel(const http3_event_log& log, ruvia::http_stream_id stream_id, ruvia::http3_transport_action action) {
    for (const auto& event : log.transport_actions_) {
        if (event.stream_id() == stream_id && event.action() == action && event.origin() == ruvia::http3_transport_action_origin::local && event.error() == ruvia::http3_error_code::request_cancelled) {
            return true;
        }
    }
    return false;
}

}  // namespace

// RFC 9114 §5.2: request streams at or above the final GOAWAY identifier were
// not processed and may be retried; the client cancels what is still open and
// no later event names them.
TEST(Ruvia, http3_client_reports_requests_beyond_goaway_as_unprocessed) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_TRUE(client.ended(0));
    ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));

    // Streams 8 and up never reach the server before it drains.
    constexpr auto notice = (ruvia::http_stream_id{1} << 62) - 4;
    constexpr std::size_t queued_requests = 40;
    std::vector<ruvia::http_stream_id> queued_ids;
    std::string final_sequence = "G";
    for (std::size_t index = 0; index < queued_requests; ++index) {
        const auto stream_id = ruvia::http_stream_id{8} + 4 * static_cast<ruvia::http_stream_id>(index);
        ASSERT_EQ(peers.client_.submit_request_head(stream_id, get_request_head), ruvia::http_submit_status::accepted);
        queued_ids.push_back(stream_id);
        final_sequence.append("UTT");
    }
    ASSERT_EQ(peers.client_.submit_request_head(notice, get_request_head), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.server_.begin_drain(), ruvia::http_submit_status::accepted);
    client.clear();
    ASSERT_TRUE(peers.to_client(client));
    // Even the notice is an inclusive cutoff for the last possible request ID.
    EXPECT_EQ(client.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{std::nullopt}));
    EXPECT_EQ(client.unprocessed_, (std::vector<ruvia::http_stream_id>{notice}));
    EXPECT_EQ(client.sequence_, "GUTT");

    ASSERT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
    client.clear();
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.goaways_.size(), std::size_t{1});
    EXPECT_EQ(client.goaways_[0], std::optional<ruvia::http_stream_id>(8));
    EXPECT_EQ(client.unprocessed_, queued_ids);
    EXPECT_EQ(client.sequence_, final_sequence);
    for (const auto stream_id : queued_ids) {
        SCOPED_TRACE(stream_id);
        EXPECT_TRUE(has_local_cancel(client, stream_id, ruvia::http3_transport_action::stop_sending));
        EXPECT_TRUE(has_local_cancel(client, stream_id, ruvia::http3_transport_action::reset_stream));
    }

    // Stream 0 already completed; stream 4 is below the cutoff and completes now.
    ASSERT_TRUE(submit_no_content_response(peers.server_, 4).has_value());
    client.clear();
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.ended(4));
    EXPECT_TRUE(client.unprocessed_.empty());

    // QUIC retires the cancelled streams without another event naming them;
    // the two completed streams close cleanly without stream_closed events.
    EXPECT_EQ(peers.client_.close_stream(notice, std::nullopt, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
    for (const auto stream_id : queued_ids) {
        EXPECT_EQ(peers.client_.close_stream(stream_id, std::nullopt, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
    }
    EXPECT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    EXPECT_EQ(peers.client_.close_stream(4, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    client.clear();
    while (auto event = peers.client_.next_event()) {
        client(*event);
    }
    EXPECT_TRUE(client.closes_.empty());
    EXPECT_TRUE(peers.client_.drained());
}

TEST(Ruvia, http3_decreasing_peer_goaway_keeps_response_open_without_readmitting_requests) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    ASSERT_EQ(peers.client_.submit_request_head(4, get_request_head), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_request_head(8, get_request_head), ruvia::http_submit_status::accepted);

    ruvia::http_response response;
    response.body("hello");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    ASSERT_TRUE(peers.server_.submit_response_head(0, response, plan).has_value());
    ASSERT_EQ(peers.server_.submit_data(0, "he").consumed_bytes_, 2U);
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "HD");

    // Feed legal finite GOAWAYs on the established server control stream.
    // IDs 4 and 8 are in transit; only stream 0 has received a response.
    for (const auto cutoff : {16U, 8U, 4U}) {
        std::string payload;
        append_quic_varint(payload, cutoff);
        std::string frame;
        append_http3_wire_frame(frame, 0x7, payload);
        ASSERT_EQ(receive_http3_wire(peers.client_, 3, frame, false, peers.timestamp_, client).status_, ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(peers.client_.peer_draining());
        EXPECT_FALSE(peers.client_.local_draining());
        // Even below the first cutoff, stream 12 cannot open after GOAWAY.
        EXPECT_EQ(peers.client_.submit_request_head(12, get_request_head), ruvia::http_submit_status::closed);
    }
    EXPECT_EQ(client.goaways_, (std::vector<std::optional<ruvia::http_stream_id>>{16, 8, 4}));
    EXPECT_EQ(client.unprocessed_, (std::vector<ruvia::http_stream_id>{8, 4}));
    EXPECT_FALSE(client.ended(0));
    for (const auto id : {8U, 4U}) {
        EXPECT_TRUE(has_local_cancel(client, id, ruvia::http3_transport_action::stop_sending));
        EXPECT_TRUE(has_local_cancel(client, id, ruvia::http3_transport_action::reset_stream));
        ASSERT_EQ(peers.client_.close_stream(id, std::nullopt, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
    }

    ASSERT_EQ(peers.server_.submit_data(0, "llo").consumed_bytes_, 3U);
    ASSERT_EQ(peers.server_.finish_stream(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.data(0), "hello");
    ASSERT_EQ(client.ends_.size(), 1U);
    EXPECT_TRUE(client.ended(0));
    EXPECT_EQ(client.transport_actions_.size(), 4U);
    EXPECT_TRUE(client.closes_.empty());
    ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(peers.client_.drained());
    EXPECT_EQ(peers.client_.submit_request_head(12, get_request_head), ruvia::http_submit_status::closed);
}

TEST(Ruvia, http3_goaway_cancels_only_receive_half_after_request_fin) {
    http3_peers peers({.qpack_max_dtable_capacity_ = 0});
    ASSERT_TRUE(peers.bind());
    http3_event_log server;
    http3_event_log client;
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(peers.client_.submit_request_head(0, get_request_head), ruvia::http_submit_status::accepted);
    // QUIC accepted the request with FIN, but the server has not processed it.
    ruvia::http3_stream_output output;
    ASSERT_EQ(peers.client_.peek_output(1024, output).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(output.stream_id_, 0U);
    ASSERT_TRUE(output.fin_);
    const auto bytes = output.byte_size();
    ASSERT_EQ(peers.client_.commit_output(0, bytes), ruvia::http3_transport_status::accepted);
    // Assume transport receipt without handing the request to this server's codec.
    ASSERT_EQ(peers.client_.acknowledge_output(0, bytes), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.unprocessed_, (std::vector<ruvia::http_stream_id>{0}));
    EXPECT_EQ(client.sequence_, "GUT");
    EXPECT_TRUE(has_local_cancel(client, 0, ruvia::http3_transport_action::stop_sending));
    EXPECT_EQ(peers.client_.close_stream(0, ruvia::http3_error_code::request_cancelled, std::nullopt), ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(peers.client_.next_event());
    EXPECT_TRUE(peers.client_.drained());
}

TEST(Ruvia, http3_rejection_after_informational_response_is_not_retryable) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
    ASSERT_EQ(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints)), ruvia::http_submit_status::accepted);
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.headers_.size(), 1U);
    ASSERT_TRUE(client.headers_.front().status_.has_value());
    ASSERT_EQ(client.headers_.front().status_->value(), 103U);

    ASSERT_EQ(peers.client_.shutdown_stream_read(0, ruvia::http3_error_code::request_rejected), ruvia::http3_transport_status::accepted);
    while (auto event = peers.client_.next_event()) {
        client(*event);
    }
    EXPECT_TRUE(client.unprocessed_.empty());
    ASSERT_EQ(client.transport_actions_.size(), 1U);
    EXPECT_EQ(client.transport_actions_.front().origin(), ruvia::http3_transport_action_origin::peer);
    EXPECT_EQ(client.transport_actions_.front().action(), ruvia::http3_transport_action::reset_stream);
    EXPECT_EQ(client.transport_actions_.front().error(), ruvia::http3_error_code::request_rejected);
    ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.ended(0));
}

// RFC 9114 §4.1.1: only a request without a response head can be reported
// as unprocessed.
TEST(Ruvia, http3_client_reports_rejected_requests_as_unprocessed_before_any_response_head) {
    for (const bool peer_reset : {true, false}) {
        SCOPED_TRACE(peer_reset);
        http3_peers peers;
        ASSERT_TRUE(peers.bind());
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
        // RESET_STREAM ends the client's receive half, STOP_SENDING its send half.
        const auto terminate = [&](ruvia::http_stream_id stream_id) {
            return peer_reset ? peers.client_.shutdown_stream_read(stream_id, ruvia::http3_error_code::request_rejected) : peers.client_.shutdown_stream_write(stream_id, ruvia::http3_error_code::request_rejected);
        };
        ASSERT_EQ(terminate(0), ruvia::http3_transport_status::accepted);
        http3_event_log client;
        while (auto event = peers.client_.next_event()) {
            client(*event);
        }
        EXPECT_EQ(client.unprocessed_, (std::vector<ruvia::http_stream_id>{0}));
        EXPECT_EQ(client.sequence_, std::string("UT"));
        // The client cancels the half the server's frame left open.
        EXPECT_TRUE(has_local_cancel(client, 0, peer_reset ? ruvia::http3_transport_action::reset_stream : ruvia::http3_transport_action::stop_sending));
        EXPECT_EQ(peers.client_.close_stream(0, ruvia::http3_error_code::request_rejected, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
        EXPECT_FALSE(peers.client_.next_event().has_value());

        ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));
        ruvia::http_response head;
        ASSERT_TRUE(peers.server_.submit_streaming_response_head(4, std::move(head)).has_value());
        client.clear();
        ASSERT_TRUE(peers.to_client(client));
        ASSERT_EQ(client.headers_.size(), std::size_t{1});
        ASSERT_EQ(terminate(4), ruvia::http3_transport_status::accepted);
        client.clear();
        while (auto event = peers.client_.next_event()) {
            client(*event);
        }
        EXPECT_TRUE(client.unprocessed_.empty());
        ASSERT_EQ(client.transport_actions_.size(), std::size_t{1});
        EXPECT_EQ(client.transport_actions_[0].stream_id(), 4);
        EXPECT_EQ(client.transport_actions_[0].origin(), ruvia::http3_transport_action_origin::peer);
        EXPECT_EQ(client.transport_actions_[0].error(), ruvia::http3_error_code::request_rejected);
    }
}

namespace {

struct http3_observation final {
    static void frame(void* context, const ruvia::http3_frame_metadata& metadata) noexcept {
        static_cast<http3_observation*>(context)->frames_.push_back(metadata);
    }
    static void field(void* context, const ruvia::http3_field_metadata& metadata) noexcept {
        auto& self = *static_cast<http3_observation*>(context);
        self.fields_.push_back({metadata.stream_id_, metadata.section_, metadata.field_index_, metadata.phase_, std::string(metadata.name_), std::string(metadata.value_)});
    }

    struct field_record final {
        ruvia::http_stream_id stream_id_;
        ruvia::http3_field_section_kind section_;
        std::size_t field_index_;
        ruvia::http3_field_observation_phase phase_;
        std::string name_;
        std::string value_;
    };

    std::vector<ruvia::http3_frame_metadata> frames_;
    std::vector<field_record> fields_;
};

}  // namespace

// The observers see the received frame headers and QPACK field sections in
// wire order, before HTTP validation.
TEST(Ruvia, http3_frame_and_field_observers_report_received_wire_order) {
    http3_observation observation;
    http3_peers peers({.frame_observer_ = &http3_observation::frame, .field_observer_ = &http3_observation::field, .observer_context_ = &observation});
    ASSERT_TRUE(peers.bind());
    ASSERT_EQ(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming()}), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_data(0, "abc").status_, ruvia::http_data_submit_status::complete);
    constexpr std::array trailers{ruvia::http_header_view{"x-checksum", "c2f1"}};
    ASSERT_EQ(peers.client_.finish_request(0, trailers), ruvia::http_finish_status::accepted);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_TRUE(server.ended(0));

    ASSERT_FALSE(observation.frames_.empty());
    for (std::size_t index = 0; index < observation.frames_.size(); ++index) {
        EXPECT_EQ(observation.frames_[index].observation_sequence_, index);
    }
    // The client control stream opens with SETTINGS (RFC 9114 §6.2.1).
    const auto control = std::ranges::find_if(observation.frames_, [](const auto& frame) {
        return frame.stream_id_ == 2;
    });
    ASSERT_NE(control, observation.frames_.end());
    EXPECT_EQ(control->type_, ruvia::http3_frame_type::settings);
    std::vector<ruvia::http3_frame_metadata> request;
    std::ranges::copy_if(observation.frames_, std::back_inserter(request), [](const auto& frame) {
        return frame.stream_id_ == 0;
    });
    ASSERT_EQ(request.size(), std::size_t{3});
    EXPECT_EQ(request[0].type_, ruvia::http3_frame_type::headers);
    EXPECT_EQ(request[1].type_, ruvia::http3_frame_type::data);
    EXPECT_EQ(request[1].payload_length_, std::uint64_t{3});
    EXPECT_EQ(request[2].type_, ruvia::http3_frame_type::headers);
    EXPECT_LT(request[0].observation_sequence_, request[1].observation_sequence_);
    EXPECT_LT(request[1].observation_sequence_, request[2].observation_sequence_);
    // QPACK encoder and decoder streams carry no frames.
    EXPECT_TRUE(std::ranges::none_of(observation.frames_, [](const auto& frame) {
        return frame.stream_id_ == 6 || frame.stream_id_ == 10;
    }));

    using phase = ruvia::http3_field_observation_phase;
    using section = ruvia::http3_field_section_kind;
    ASSERT_FALSE(observation.fields_.empty());
    const auto& begin = observation.fields_.front();
    EXPECT_EQ(begin.stream_id_, 0);
    EXPECT_EQ(begin.section_, section::header);
    EXPECT_EQ(begin.phase_, phase::begin);
    EXPECT_TRUE(begin.name_.empty() && begin.value_.empty());
    const auto header_end = std::ranges::find_if(observation.fields_, [](const auto& record) {
        return record.phase_ == phase::end;
    });
    ASSERT_NE(header_end, observation.fields_.end());
    EXPECT_EQ(header_end->section_, section::header);
    std::size_t header_fields = 0;
    bool saw_method = false;
    for (auto record = observation.fields_.begin() + 1; record != header_end; ++record) {
        EXPECT_EQ(record->phase_, phase::field);
        EXPECT_EQ(record->section_, section::header);
        EXPECT_EQ(record->field_index_, header_fields++);
        saw_method = saw_method || (record->name_ == ":method" && record->value_ == "POST");
    }
    EXPECT_TRUE(saw_method);
    EXPECT_EQ(header_end->field_index_, header_fields);
    ASSERT_EQ(observation.fields_.end() - header_end, 4);
    const auto trailer = header_end + 1;
    EXPECT_EQ(trailer[0].section_, section::trailer);
    EXPECT_EQ(trailer[0].phase_, phase::begin);
    EXPECT_EQ(trailer[1].section_, section::trailer);
    EXPECT_EQ(trailer[1].phase_, phase::field);
    EXPECT_EQ(trailer[1].name_, "x-checksum");
    EXPECT_EQ(trailer[1].value_, "c2f1");
    EXPECT_EQ(trailer[2].section_, section::trailer);
    EXPECT_EQ(trailer[2].phase_, phase::end);
    EXPECT_EQ(trailer[2].field_index_, std::size_t{1});
}

TEST(Ruvia, http3_settings_and_datagrams_are_negotiated_and_stream_scoped) {
    http3_peers peers({.enable_connect_protocol_ = true, .enable_h3_datagram_ = true}, {.enable_h3_datagram_ = true});
    EXPECT_TRUE(peers.bind());
    EXPECT_TRUE(!peers.client_.peer_settings().has_value());
    http3_event_log log;
    EXPECT_TRUE(peers.to_client(log));
    EXPECT_TRUE(peers.to_server(log));
    const auto settings = peers.client_.peer_settings();
    EXPECT_TRUE(settings && settings->enable_connect_protocol_ && settings->h3_datagram_);
    EXPECT_TRUE(!peers.client_.datagram_prefix(0));
    EXPECT_TRUE(peers.send_request(0, get_request_head, false, log));
    const auto prefix = peers.client_.datagram_prefix(0);
    EXPECT_TRUE(prefix && prefix->size_ == 1 && prefix->bytes_[0] == std::byte{0});
    const std::string wire("\0\0echo", 6);
    EXPECT_TRUE(peers.server_.read_datagram(http3_bytes(wire)).status_ == ruvia::http3_transport_status::accepted);
    // Public input calls must drain the prior event before appending more.
    EXPECT_TRUE(peers.server_.read_datagram(http3_bytes(wire)).status_ == ruvia::http3_transport_status::events_pending);
    auto event = peers.server_.next_event();
    auto* datagram = event ? event->datagram() : nullptr;
    ASSERT_NE(datagram, nullptr);
    EXPECT_EQ(datagram->stream_id(), 0U);
    EXPECT_EQ(datagram->bytes().data(), http3_bytes(wire).data() + 1);
    EXPECT_EQ(std::move(*datagram).take_text(), std::string_view("\0echo", 5));
    EXPECT_TRUE(datagram->bytes().empty());
    EXPECT_TRUE(!peers.server_.next_event());
    // An unknown request stream is dropped, not retained for future streams.
    const std::string unknown("\1\0echo", 6);
    EXPECT_TRUE(peers.server_.read_datagram(http3_bytes(unknown)).status_ == ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(!peers.server_.next_event());
    EXPECT_TRUE(peers.server_.close_stream(0, ruvia::http3_error_code::request_cancelled, ruvia::http3_error_code::request_cancelled) == ruvia::http3_transport_status::accepted);
    while (peers.server_.next_event()) {
    }
    EXPECT_TRUE(!peers.server_.datagram_prefix(0));
    EXPECT_TRUE(peers.server_.read_datagram(http3_bytes(wire)).status_ == ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(!peers.server_.next_event());
}

TEST(Ruvia, http3_owned_datagrams_survive_input_reuse_and_transfer_binary_payloads) {
    http3_peers peers({.enable_h3_datagram_ = true, .own_data_events_ = true}, {.enable_h3_datagram_ = true});
    ASSERT_TRUE(peers.bind());
    http3_event_log log;
    ASSERT_TRUE(peers.send_request(0, get_request_head, false, log));
    for (const auto size : {0U, 8U, 1024U}) {
        SCOPED_TRACE(size);
        std::string payload(size, '\xff');
        if (!payload.empty()) {
            payload.front() = '\0';
        }
        auto wire = std::string(1, '\0') + payload;
        ASSERT_EQ(peers.server_.read_datagram(http3_bytes(wire)).status_, ruvia::http3_transport_status::accepted);
        std::ranges::fill(wire, '\0');
        auto first = peers.server_.next_event();
        ASSERT_TRUE(first && first->datagram());
        ASSERT_EQ(peers.server_.read_datagram(http3_bytes(wire)).status_, ruvia::http3_transport_status::accepted);
        auto second = peers.server_.next_event();
        ASSERT_TRUE(second && second->datagram());
        const auto bytes = http3_bytes(payload);
        EXPECT_EQ(std::move(*first->datagram()).take_bytes(), std::vector<std::byte>(bytes.begin(), bytes.end()));
        EXPECT_TRUE(first->datagram()->bytes().empty());
        EXPECT_EQ(std::move(*second->datagram()).take_text(), std::string(size, '\0'));
        EXPECT_TRUE(second->datagram()->text().empty());
    }
}

TEST(Ruvia, http3_datagram_truncated_prefix_and_disabled_setting_are_connection_errors) {
    auto enabled = ruvia::http3_connection::server({.enable_h3_datagram_ = true});
    const auto truncated = enabled.read_datagram(http3_bytes("\x40"));
    EXPECT_TRUE(truncated.status_ == ruvia::http3_transport_status::protocol_error);
    EXPECT_EQ(truncated.error_code_, std::optional(ruvia::http3_error_code::datagram_error));
    auto disabled = ruvia::http3_connection::server();
    const std::string wire("\0hello", 6);
    EXPECT_TRUE(disabled.read_datagram(http3_bytes(wire)).status_ == ruvia::http3_transport_status::protocol_error);
}

TEST(Ruvia, http3_control_bind_rejects_wrong_stream_classes_without_consuming_the_binding) {
    auto client = ruvia::http3_connection::client({});
    EXPECT_EQ(client.bind_control_streams(0, 6, 10), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(client.bind_control_streams(2, 7, 10), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(client.bind_control_streams(2, 6, 11), ruvia::http3_transport_status::invalid_state);
    EXPECT_EQ(client.bind_control_streams(2, 6, 10), ruvia::http3_transport_status::accepted);
}

TEST(Ruvia, http3_rejects_settings_that_do_not_fit_a_wire_integer) {
    constexpr auto too_large = std::uint64_t{1} << 62;
    EXPECT_THROW((void)ruvia::http3_connection::server({.max_field_section_size_ = too_large}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http3_connection::server({.qpack_max_dtable_capacity_ = too_large}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http3_connection::server({.qpack_blocked_streams_ = too_large}), std::invalid_argument);
}

TEST(Ruvia, http3_origin_frame_advertises_initial_and_dynamic_origins) {
    constexpr std::array<std::string_view, 2> initial_origins{
        "https://example.test",
        "https://api.example.test:8443",
    };
    http3_peers peers({.origins_ = initial_origins});
    EXPECT_TRUE(peers.bind());

    http3_event_log client_log;
    EXPECT_TRUE(peers.to_client(client_log));
    EXPECT_EQ(client_log.origins_.size(), std::size_t{1});
    if (client_log.origins_.size() == 1) {
        EXPECT_EQ(client_log.origins_[0].size(), std::size_t{2});
        if (client_log.origins_[0].size() == 2) {
            EXPECT_EQ(client_log.origins_[0][0], std::string("https://example.test"));
            EXPECT_EQ(client_log.origins_[0][1], std::string("https://api.example.test:8443"));
        }
    }

    constexpr std::array<std::string_view, 1> dynamic_origins{"https://cdn.example.test"};
    EXPECT_TRUE(peers.client_.submit_origin_advertisement(dynamic_origins) == ruvia::http_submit_status::invalid_state);
    EXPECT_TRUE(peers.server_.submit_origin_advertisement(dynamic_origins) == ruvia::http_submit_status::accepted);
    EXPECT_TRUE(peers.server_.submit_origin_advertisement(std::span<const std::string_view>{}) == ruvia::http_submit_status::accepted);
    constexpr std::array<std::string_view, 1> invalid_origin{"not-an-origin"};
    EXPECT_THROW((void)ruvia::http3_connection::server({.origins_ = invalid_origin}), std::invalid_argument);
    EXPECT_TRUE(peers.server_.submit_origin_advertisement(invalid_origin) == ruvia::http_submit_status::invalid_message);

    client_log.clear();
    EXPECT_TRUE(peers.to_client(client_log));
    EXPECT_EQ(client_log.origins_.size(), std::size_t{2});
    if (client_log.origins_.size() == 2) {
        EXPECT_EQ(client_log.origins_[0].size(), std::size_t{1});
        if (!client_log.origins_[0].empty()) {
            EXPECT_EQ(client_log.origins_[0][0], std::string("https://cdn.example.test"));
        }
        EXPECT_TRUE(client_log.origins_[1].empty());
    }
}

TEST(Ruvia, http3_fragmented_origin_frames_share_control_ack_budget) {
    constexpr std::array<std::string_view, 1> initial_origins{"https://initial.example.test"};
    constexpr std::array<std::string_view, 3> dynamic_origins{"https://example.test", "https://api.example.test:8443", "https://cdn.example.test"};
    constexpr auto payload_size = 2 * dynamic_origins.size() + dynamic_origins[0].size() + dynamic_origins[1].size() + dynamic_origins[2].size();
    // One type byte and a two-byte length for the list, then a two-byte empty frame.
    constexpr auto output_budget = 3 + payload_size + 2;
    constexpr ruvia::http_stream_id server_control_stream = 3;
    http3_peers peers({.max_stream_output_bytes_ = output_budget, .origins_ = initial_origins});
    ASSERT_TRUE(peers.bind());
    ASSERT_EQ(peers.server_.submit_origin_advertisement(dynamic_origins), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);

    http3_event_log client_log;
    std::vector<http3_withheld_acknowledgement> withheld;
    ASSERT_TRUE(relay_http3(peers.server_, peers.client_, client_log, peers.timestamp_, &withheld, 1));
    ASSERT_TRUE(peers.client_.peer_settings().has_value());
    const std::vector<std::string> initial(initial_origins.begin(), initial_origins.end());
    const std::vector<std::string> dynamic(dynamic_origins.begin(), dynamic_origins.end());
    EXPECT_EQ(client_log.origins_, (std::vector<std::vector<std::string>>{initial, dynamic, {}}));
    EXPECT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::backpressured);

    std::size_t control_bytes = 0;
    for (const auto& acknowledgement : withheld) {
        if (acknowledgement.stream_id_ == server_control_stream) {
            control_bytes += acknowledgement.bytes_;
        } else {
            ASSERT_EQ(peers.server_.acknowledge_output(acknowledgement.stream_id_, acknowledgement.bytes_), ruvia::http3_transport_status::accepted);
        }
    }
    // This wire ACK spans both nghttp3's control bytes and the first byte
    // of the dynamic ORIGIN. It cannot free enough space for an empty frame.
    ASSERT_GT(control_bytes, output_budget);
    ASSERT_EQ(peers.server_.acknowledge_output(server_control_stream, control_bytes - output_budget + 1), ruvia::http3_transport_status::accepted);
    EXPECT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::backpressured);
    ASSERT_EQ(peers.server_.acknowledge_output(server_control_stream, output_budget - 1), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.submit_origin_advertisement(dynamic_origins), ruvia::http_submit_status::accepted);
    client_log.clear();
    ASSERT_TRUE(peers.to_client(client_log));
    EXPECT_EQ(client_log.origins_, (std::vector<std::vector<std::string>>{dynamic}));
}

TEST(Ruvia, http3_origin_offer_survives_appends_and_ack_of_earlier_control_bytes) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log client;
    std::vector<http3_withheld_acknowledgement> withheld;
    ASSERT_TRUE(peers.to_client(client, &withheld));

    constexpr ruvia::http_stream_id control = 3;
    auto& server = peers.server_;
    ASSERT_EQ(server.submit_origin_advertisement({"https://a.test"}), ruvia::http_submit_status::accepted);
    ruvia::http3_stream_output offer;
    ASSERT_EQ(server.peek_output(1024, offer).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(offer.stream_id_, control);
    EXPECT_FALSE(server.output_flushed(control));
    ASSERT_TRUE(acknowledge_http3(server, withheld));

    // These frames must not extend the offer, even before its first commit.
    ASSERT_EQ(server.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);
    ASSERT_EQ(server.submit_origin_advertisement({"https://second.example.test", "https://third.example.test"}), ruvia::http_submit_status::accepted);
    const auto bytes = offer.byte_size();
    ASSERT_EQ(server.commit_output(control, bytes), ruvia::http3_transport_status::accepted);
    for (std::size_t i = 0; i < offer.buffer_count_; ++i) {
        ASSERT_EQ(receive_http3_wire(peers.client_, control, ruvia::as_chars(offer.buffers_[i]), false, peers.timestamp_, client).status_, ruvia::http3_transport_status::accepted);
    }
    ASSERT_EQ(server.acknowledge_output(control, bytes), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(relay_http3(server, peers.client_, client, peers.timestamp_, nullptr, 7));
    EXPECT_EQ(client.origins_, (std::vector<std::vector<std::string>>{{"https://a.test"}, {}, {"https://second.example.test", "https://third.example.test"}}));
    EXPECT_TRUE(server.output_flushed(control));
}

TEST(Ruvia, http3_origin_ack_skips_a_goaway_between_advertisements) {
    constexpr ruvia::http_stream_id control = 3;
    http3_peers peers({.max_stream_output_bytes_ = 3});
    ASSERT_TRUE(peers.bind());
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));

    // ACK the type byte before the rest of this empty ORIGIN is even written.
    ASSERT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);
    ruvia::http3_stream_output output;
    ASSERT_EQ(peers.server_.peek_output(1, output).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(output.stream_id_, control);
    ASSERT_EQ(peers.server_.commit_output(control, 1), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.client_.read_stream(control, output.buffers_[0], ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.acknowledge_output(control, 1), ruvia::http3_transport_status::accepted);

    std::vector<http3_withheld_acknowledgement> withheld;
    ASSERT_TRUE(peers.to_client(client, &withheld));
    ASSERT_EQ(peers.server_.begin_drain(), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_client(client, &withheld));
    ASSERT_EQ(client.origins_.size(), 2U);
    ASSERT_EQ(client.goaways_.size(), 1U);

    std::size_t bytes = 0;
    for (const auto& ack : withheld) {
        ASSERT_EQ(ack.stream_id_, control);
        bytes += ack.bytes_;
    }
    // Through GOAWAY there is only one free byte. The next ORIGIN byte
    // releases just enough budget for another two-byte frame.
    ASSERT_GT(bytes, 3U);
    ASSERT_EQ(peers.server_.acknowledge_output(control, bytes - 2), ruvia::http3_transport_status::accepted);
    EXPECT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::backpressured);
    ASSERT_EQ(peers.server_.acknowledge_output(control, 1), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.server_.acknowledge_output(control, 1), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.origins_.size(), 3U);
}

TEST(Ruvia, http3_origin_drain_waits_for_queued_control_output) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log client_log;
    http3_event_log server_log;
    ASSERT_TRUE(peers.to_client(client_log));
    ASSERT_TRUE(peers.to_server(server_log));

    ASSERT_EQ(peers.server_.submit_origin_advertisement({}), ruvia::http_submit_status::accepted);
    constexpr ruvia::http_stream_id server_control_stream = 3;
    EXPECT_FALSE(peers.server_.output_flushed(server_control_stream));
    ruvia::http3_stream_output first;
    ASSERT_EQ(peers.server_.peek_output(1, first).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(first.stream_id_, server_control_stream);
    ASSERT_EQ(first.byte_size(), 1U);
    EXPECT_EQ(peers.server_.commit_output(server_control_stream, 2), ruvia::http3_transport_status::invalid_state);
    ASSERT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
    std::size_t committed_bytes = 0;
    for (; committed_bytes < 64; ++committed_bytes) {
        ruvia::http3_stream_output output;
        const auto offered = peers.server_.peek_output(64, output);
        if (offered.status_ == ruvia::http3_transport_status::would_block) {
            break;
        }
        ASSERT_EQ(offered.status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(output.stream_id_, server_control_stream);
        ASSERT_FALSE(output.buffers_[0].empty());
        // QUIC accepts just the first byte of the offer, without an ACK yet.
        ASSERT_EQ(peers.server_.commit_output(server_control_stream, 1), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.client_.read_stream(server_control_stream, output.buffers_[0].first(1), ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
        while (auto event = peers.client_.next_event()) {
            client_log(*event);
        }
        if (client_log.origins_.empty() || client_log.goaways_.empty()) {
            EXPECT_FALSE(peers.server_.drained());
        }
    }
    ASSERT_EQ(client_log.goaways_.size(), 1);
    ASSERT_EQ(client_log.origins_.size(), 1);
    EXPECT_TRUE(client_log.origins_.front().empty());
    EXPECT_TRUE(peers.server_.output_flushed(server_control_stream));
    EXPECT_TRUE(peers.server_.drained());
    ASSERT_EQ(peers.server_.acknowledge_output(server_control_stream, committed_bytes), ruvia::http3_transport_status::accepted);
}

TEST(Ruvia, http3_push_credit_preserves_following_request_priority_update) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    server.clear();

    // Credit starts at zero and increases across the QUIC varint boundary.
    // The server need not use the credit to accept it (RFC 9114 §7.2.7).
    std::string control;
    append_http3_wire_frame(control, 0x0d, std::string_view("\0", 1));
    std::string credit;
    append_quic_varint(credit, 64);
    append_http3_wire_frame(control, 0x0d, credit);
    const auto split = control.size() - 1;
    std::string priority;
    append_quic_varint(priority, 0);
    priority.append("u=1, i");
    append_http3_wire_frame(control, 0xf0700, priority);
    const std::string_view wire(control);
    ASSERT_EQ(receive_http3_wire(peers.server_, 2, wire.substr(0, split), false, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(receive_http3_wire(peers.server_, 2, wire.substr(split), false, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(server.sequence_.empty());
    const auto updated = peers.server_.stream_priority(0);
    ASSERT_TRUE(updated);
    EXPECT_EQ(updated->urgency_.value(), 1);
    EXPECT_TRUE(updated->incremental_);

    ASSERT_TRUE(peers.send_request(4, {.authority_ = "example.test", .target_ = "/next"}, true, server));
    ASSERT_EQ(server.headers_.size(), 1U);
    EXPECT_EQ(server.headers_[0].stream_id_, 4U);
    EXPECT_EQ(server.headers_[0].field(":path"), "/next");
    EXPECT_TRUE(server.ended(4));
    ASSERT_TRUE(submit_no_content_response(peers.server_, 4).has_value());
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.ended(4));
}

TEST(Ruvia, http3_priority_headers_and_priority_update_frames_reprioritize_streams) {
    http3_peers peers;
    EXPECT_TRUE(peers.bind());
    http3_event_log client_log;
    http3_event_log server_log;
    EXPECT_TRUE(peers.to_client(client_log));
    EXPECT_TRUE(peers.to_server(server_log));

    constexpr std::array priority_fields{ruvia::http_header_view{"priority", "u=1"}};
    const ruvia::http_request_head_view prioritized_request_head{.authority_ = "example.test", .target_ = "/resource", .headers_ = priority_fields};
    EXPECT_TRUE(peers.send_request(0, prioritized_request_head, true, server_log));
    const auto initial_priority = peers.server_.stream_priority(0);
    ASSERT_TRUE(initial_priority);
    EXPECT_EQ(initial_priority->urgency_.value(), 1);
    EXPECT_FALSE(initial_priority->incremental_);

    ASSERT_TRUE(peers.send_request(4, get_request_head, true, server_log));
    const auto default_priority = peers.server_.stream_priority(4);
    ASSERT_TRUE(default_priority);
    EXPECT_EQ(default_priority->urgency_.value(), 3);
    EXPECT_FALSE(default_priority->incremental_);

    ASSERT_EQ(peers.client_.submit_priority_update(0, {.urgency_ = 5, .incremental_ = true}), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_server(server_log));
    const auto updated_priority = peers.server_.stream_priority(0);
    ASSERT_TRUE(updated_priority);
    EXPECT_EQ(updated_priority->urgency_.value(), 5);
    EXPECT_TRUE(updated_priority->incremental_);

    ruvia::http_response response;
    response.header("Priority", "u=2");
    response.body("prioritized");
    EXPECT_TRUE(peers.server_.submit_response_head(0, response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response)).has_value());
    // A response header overrides only its own members, unlike PRIORITY_UPDATE.
    const auto overridden = peers.server_.stream_priority(0);
    ASSERT_TRUE(overridden);
    EXPECT_EQ(overridden->urgency_.value(), 2);
    EXPECT_TRUE(overridden->incremental_);
    EXPECT_EQ(peers.server_.submit_data(0, response.body()).consumed_bytes_, response.body().size());
    EXPECT_TRUE(peers.server_.finish_stream(0) == ruvia::http_finish_status::accepted);
    EXPECT_TRUE(peers.to_client(client_log));
    ASSERT_EQ(client_log.headers_.size(), std::size_t{1});
    EXPECT_EQ(client_log.headers_[0].field("priority"), "u=2");

    ASSERT_EQ(peers.client_.submit_priority_update(4, {.urgency_ = 6, .incremental_ = true}), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_server(server_log));
    ruvia::http_response second_response;
    second_response.header("Priority", "u=9, i=?0");
    ASSERT_TRUE(peers.server_.submit_response_head(4, second_response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, second_response)).has_value());
    const auto second_priority = peers.server_.stream_priority(4);
    ASSERT_TRUE(second_priority);
    EXPECT_EQ(second_priority->urgency_.value(), 6);
    EXPECT_FALSE(second_priority->incremental_);
}

TEST(Ruvia, http3_priority_updates_reset_defaults_across_stream_id_varint_boundary) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log client_log;
    http3_event_log server_log;
    ASSERT_TRUE(peers.to_client(client_log));
    ASSERT_TRUE(peers.to_server(server_log));

    constexpr std::array headers{
        ruvia::http_header_view{"priority", R"(u=7;marker, i, extension=(3.14;a "x\\y" :YWJj:);*flag)"},
    };
    const ruvia::http_request_head_view request{.authority_ = "example.test", .target_ = "/resource", .headers_ = headers};
    // Client-initiated bidirectional stream IDs increment by four. Open them
    // in order through the last one-byte ID (60) and the first two-byte ID (64).
    for (std::uint64_t id = 0; id <= 64; id += 4) {
        ASSERT_TRUE(peers.send_request(id, request, true, server_log));
    }
    const auto check_priority = [&](ruvia::http_stream_id id, std::uint8_t urgency, bool incremental) {
        SCOPED_TRACE(id);
        const auto actual = peers.server_.stream_priority(id);
        ASSERT_TRUE(actual.has_value());
        EXPECT_EQ(actual->urgency_.value(), urgency);
        EXPECT_EQ(actual->incremental_, incremental);
    };
    const auto update_priority = [&](ruvia::http_stream_id id, ruvia::http_priority_fields fields) {
        ASSERT_TRUE(peers.client_.submit_priority_update(id, fields) == ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_server(server_log));
    };
    check_priority(60, 7, true);
    check_priority(64, 7, true);
    ASSERT_NO_FATAL_FAILURE(update_priority(60, {.incremental_ = true}));
    check_priority(60, 3, true);
    check_priority(64, 7, true);
    ASSERT_NO_FATAL_FAILURE(update_priority(64, {.urgency_ = 0}));
    check_priority(60, 3, true);
    check_priority(64, 0, false);
    ASSERT_NO_FATAL_FAILURE(update_priority(64, {}));
    check_priority(60, 3, true);
    check_priority(64, 3, false);
}

TEST(Ruvia, http3_latest_priority_update_beats_a_later_arriving_request_header) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log client_log;
    http3_event_log server_log;
    ASSERT_TRUE(peers.to_client(client_log));
    ASSERT_TRUE(peers.to_server(server_log));

    constexpr std::array fields{ruvia::http_header_view{"priority", "u=7"}};
    const ruvia::http_request_head_view request{.authority_ = "example.test", .target_ = "/resource", .headers_ = fields};
    ASSERT_EQ(peers.client_.submit_request_head(0, request), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.block_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.client_.submit_priority_update(0, {.urgency_ = 1}), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_priority_update(0, {.incremental_ = true}), ruvia::http_submit_status::accepted);
    // Control-stream frames can arrive before any bytes on the request stream.
    ASSERT_TRUE(relay_http3(peers.client_, peers.server_, server_log, peers.timestamp_, nullptr, 1));
    ASSERT_TRUE(server_log.headers_.empty());

    ASSERT_EQ(peers.client_.unblock_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_server(server_log));
    ASSERT_EQ(server_log.headers_.size(), 1U);
    EXPECT_EQ(server_log.headers_[0].field("priority"), "u=7");
    const auto priority = peers.server_.stream_priority(0);
    ASSERT_TRUE(priority);
    EXPECT_EQ(priority->urgency_.value(), 3);
    EXPECT_TRUE(priority->incremental_);
}

TEST(Ruvia, http3_priority_updates_reschedule_queued_response_data) {
    struct scheduling_case final {
        ruvia::http_priority_fields update_;
        ruvia::http_priority effective_;
        ruvia::http_stream_id first_stream_;
        bool interleaved_;
    };
    const scheduling_case cases[]{
        {{}, {3, false}, 4, false},
        {{.urgency_ = 2}, {2, false}, 0, false},
        {{.urgency_ = 2, .incremental_ = true}, {2, true}, 0, true},
    };
    const std::string first_body(4096, 'a');
    const std::string second_body(4096, 'b');
    for (const auto& test : cases) {
        SCOPED_TRACE(ruvia::format_http_priority(test.update_));
        http3_peers peers;
        ASSERT_TRUE(peers.bind());
        http3_event_log client_log;
        http3_event_log server_log;
        ASSERT_TRUE(peers.to_client(client_log));
        ASSERT_TRUE(peers.to_server(server_log));

        constexpr std::array first_fields{ruvia::http_header_view{"priority", "u=0, i"}};
        constexpr std::array second_fields{ruvia::http_header_view{"priority", "u=2, i"}};
        ASSERT_TRUE(peers.send_request(0, {.authority_ = "example.test", .target_ = "/first", .headers_ = first_fields}, true, server_log));
        ASSERT_TRUE(peers.send_request(4, {.authority_ = "example.test", .target_ = "/second", .headers_ = second_fields}, true, server_log));
        for (const auto& [id, body] : {std::pair{0, std::string_view(first_body)}, std::pair{4, std::string_view(second_body)}}) {
            ruvia::http_response response;
            response.body(body);
            ASSERT_TRUE(peers.server_.submit_response_head(id, response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response)).has_value());
            ASSERT_EQ(peers.server_.submit_data(id, response.body()).consumed_bytes_, body.size());
            ASSERT_EQ(peers.server_.finish_stream(id), ruvia::http_finish_status::accepted);
        }

        ASSERT_EQ(peers.client_.submit_priority_update(0, test.update_), ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_server(server_log));
        const auto updated = peers.server_.stream_priority(0);
        ASSERT_TRUE(updated);
        EXPECT_EQ(updated->urgency_, test.effective_.urgency_);
        EXPECT_EQ(updated->incremental_, test.effective_.incremental_);
        const auto untouched = peers.server_.stream_priority(4);
        ASSERT_TRUE(untouched);
        EXPECT_EQ(untouched->urgency_.value(), 2);
        EXPECT_TRUE(untouched->incremental_);

        bool interleaved = false;
        const auto consume = [&](const ruvia::http3_event& event) {
            if (const auto* data = event.data(); data && data->stream_id() != test.first_stream_ && !client_log.ended(test.first_stream_)) {
                interleaved = true;
            }
            client_log(event);
        };
        ASSERT_TRUE(relay_http3(peers.server_, peers.client_, consume, peers.timestamp_, nullptr, 1024));
        ASSERT_FALSE(client_log.body_.empty());
        EXPECT_EQ(client_log.body_.front().first, test.first_stream_);
        EXPECT_EQ(interleaved, test.interleaved_);
        EXPECT_EQ(client_log.data(0), first_body);
        EXPECT_EQ(client_log.data(4), second_body);
        EXPECT_TRUE(client_log.ended(0));
        EXPECT_TRUE(client_log.ended(4));
    }
}

TEST(Ruvia, http3_request_enforces_declared_content_length) {
    http3_peers peers;
    EXPECT_TRUE(peers.bind());
    http3_event_log client_log;
    http3_event_log server_log;
    EXPECT_TRUE(peers.to_client(client_log));
    EXPECT_TRUE(peers.to_server(server_log));

    constexpr std::array fields{ruvia::http_header_view{"Content-Type", "application/octet-stream"}};
    EXPECT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .headers_ = fields, .content_ = ruvia::http_request_content_plan::streaming(5)}) == ruvia::http_submit_status::accepted);
    EXPECT_TRUE(peers.client_.submit_data(0, "abc").status_ == ruvia::http_data_submit_status::complete);
    // Content short of or beyond the declared length is a value failure
    // that leaves the stream open.
    EXPECT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::invalid_message);
    const auto overrun = peers.client_.submit_data(0, "def");
    EXPECT_EQ(overrun.status_, ruvia::http_data_submit_status::invalid_message);
    EXPECT_EQ(overrun.consumed_bytes_, std::size_t{0});
    EXPECT_TRUE(peers.client_.submit_data(0, "de").status_ == ruvia::http_data_submit_status::complete);
    EXPECT_TRUE(peers.client_.finish_stream(0) == ruvia::http_finish_status::accepted);
    EXPECT_TRUE(peers.to_server(server_log));
    EXPECT_EQ(server_log.data(0), "abcde");
    EXPECT_TRUE(server_log.ended(0));
    // Finished content is a caller ordering error, not a value.
    EXPECT_THROW((void)peers.client_.finish_stream(0), std::logic_error);
    EXPECT_THROW((void)peers.client_.submit_data(0, "f"), std::logic_error);
}

TEST(Ruvia, http3_concurrent_streams_interleave_partial_header_blocks) {
    http3_peers peers;
    EXPECT_TRUE(peers.bind());
    http3_event_log client_log;
    http3_event_log server_log;
    EXPECT_TRUE(peers.to_client(client_log));
    EXPECT_TRUE(peers.to_server(server_log));

    EXPECT_TRUE(peers.client_.submit_request_head(0, get_request_head) == ruvia::http_submit_status::accepted);
    EXPECT_TRUE(peers.client_.submit_request_head(4, get_request_head) == ruvia::http_submit_status::accepted);

    std::vector<std::byte> stream0;
    std::vector<std::byte> stream4;
    ruvia::http3_stream_output out;
    while (peers.client_.peek_output(64 * 1024, out).status_ == ruvia::http3_transport_status::accepted) {
        const auto size = out.byte_size();
        if (out.stream_id_ == 0 || out.stream_id_ == 4) {
            auto& dst = out.stream_id_ == 0 ? stream0 : stream4;
            for (std::size_t idx = 0; idx < out.buffer_count_; ++idx) {
                dst.insert(dst.end(), out.buffers_[idx].begin(), out.buffers_[idx].end());
            }
        } else {
            for (std::size_t idx = 0; idx < out.buffer_count_; ++idx) {
                EXPECT_TRUE(peers.server_.read_stream(out.stream_id_, out.buffers_[idx], out.fin_ ? ruvia::http_stream_end::end_stream : ruvia::http_stream_end::keep_open, 1).status_ == ruvia::http3_transport_status::accepted);
            }
        }
        EXPECT_TRUE(peers.client_.commit_output(out.stream_id_, size) == ruvia::http3_transport_status::accepted);
        if (size != 0) {
            EXPECT_TRUE(peers.client_.acknowledge_output(out.stream_id_, size) == ruvia::http3_transport_status::accepted);
        }
    }
    EXPECT_TRUE(stream0.size() > std::size_t{4});
    EXPECT_TRUE(stream4.size() > std::size_t{4});

    // Feed the first half of stream 0's HEADERS frame, then all of stream 4's
    // HEADERS frame, then the rest of stream 0's HEADERS frame.
    const auto split = stream0.size() / 2;
    EXPECT_TRUE(peers.server_.read_stream(0, std::span(stream0.data(), split), ruvia::http_stream_end::keep_open, 1).status_ == ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(peers.server_.header_block_in_progress());
    EXPECT_TRUE(peers.server_.read_stream(4, stream4, ruvia::http_stream_end::end_stream, 2).status_ == ruvia::http3_transport_status::accepted);
    while (auto ev = peers.server_.next_event()) {
        server_log(*ev);
    }
    EXPECT_TRUE(peers.server_.header_block_in_progress());
    EXPECT_TRUE(peers.server_.read_stream(0, std::span(stream0.data() + split, stream0.size() - split), ruvia::http_stream_end::end_stream, 3).status_ == ruvia::http3_transport_status::accepted);
    while (auto ev = peers.server_.next_event()) {
        server_log(*ev);
    }
    EXPECT_TRUE(!peers.server_.header_block_in_progress());
    EXPECT_EQ(server_log.headers_.size(), std::size_t{2});
}

namespace {

static_assert(std::is_nothrow_move_constructible_v<ruvia::http_stream_request_head_event>);
static_assert(!std::is_move_assignable_v<ruvia::http_stream_request_head_event>);

using field_list = std::initializer_list<http3_wire_field>;

struct received_request final {
    ruvia::http3_transport_result result_;
    http3_event_log log_;
    std::optional<ruvia::http_stream_request_head_event> head_;
};

// Sends `fields` verbatim as the HEADERS frame of request stream
// `stream_id`, which ends with it when `stream_ended`, and keeps what the
// server published. The wire reaches field sections a client never sends.
[[nodiscard]] received_request receive_request(http3_peers& peers, std::span<const http3_wire_field> fields, bool stream_ended, ruvia::http_stream_id stream_id = 0) {
    std::string wire;
    append_http3_wire_headers(wire, fields);
    received_request received;
    received.result_ = peers.server_.read_stream(stream_id, http3_bytes(wire), stream_ended ? ruvia::http_stream_end::end_stream : ruvia::http_stream_end::keep_open, peers.timestamp_++);
    while (auto event = peers.server_.next_event()) {
        received.log_(*event);
        if (auto* head = event->request_head()) {
            received.head_.emplace(std::move(*head));
        }
    }
    return received;
}

// A malformed request is a stream error of type H3_MESSAGE_ERROR (RFC 9114
// §4.1.2) that no message event reveals.
[[nodiscard]] bool rejected(const received_request& received, const ruvia::http3_connection& server, ruvia::http_stream_id stream_id = 0) {
    return !received.head_.has_value() && !received.log_.names_message(stream_id) && rejected_http3_message(received.result_, server, received.log_, stream_id);
}

[[nodiscard]] bool parses(field_list fields, bool stream_ended = true) {
    http3_peers peers;
    EXPECT_TRUE(peers.bind());
    const auto received = receive_request(peers, std::span(fields.begin(), fields.size()), stream_ended);
    if (received.head_.has_value()) {
        EXPECT_TRUE(received.log_.transport_actions_.empty());
        return true;
    }
    EXPECT_TRUE(rejected(received, peers.server_));
    return false;
}

[[nodiscard]] std::optional<ruvia::http_server_expectation_plan> expectation_plan(field_list fields, bool stream_ended, ruvia::http_unsupported_expectation_policy policy) {
    http3_peers peers;
    EXPECT_TRUE(peers.bind());
    const auto received = receive_request(peers, std::span(fields.begin(), fields.size()), stream_ended);
    if (!received.head_) {
        return std::nullopt;
    }
    return received.head_->expectation_plan(policy);
}

}  // namespace

// A GET decoded by nghttp3 maps to an http_request: the query is split from
// :path, Host comes from :authority, and split Cookie crumbs are rejoined
// with "; " (RFC 9114 §4.2.1).
TEST(Ruvia, http3_request_head_parses_get_received_over_nghttp3) {
    http3_peers peers;
    EXPECT_TRUE(peers.bind());
    constexpr std::array request_fields{
        ruvia::http_header_view{"cookie", "session=abc"},
        ruvia::http_header_view{"accept", "text/html"},
        ruvia::http_header_view{"cookie", "theme=dark"},
    };
    EXPECT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.authority_ = "example.test", .target_ = "/search?q=h3&page=2", .headers_ = request_fields}) == ruvia::http_submit_status::accepted);
    std::optional<ruvia::http_stream_request_head_event> head;
    EXPECT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
        if (auto* received = event.request_head()) {
            EXPECT_EQ(received->stream_id(), ruvia::http_stream_id{0});
            head.emplace(std::move(*received));
        }
    }));
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(head->stream_id(), ruvia::http_stream_id{0});
    EXPECT_TRUE(head->method() == "GET");
    EXPECT_TRUE(head->scheme() == "https");
    EXPECT_TRUE(head->authority() == "example.test");
    EXPECT_TRUE(head->path() == "/search?q=h3&page=2");
    EXPECT_TRUE(!head->connect());
    EXPECT_TRUE(head->stream_ended());
    EXPECT_FALSE(head->early_data());
    EXPECT_TRUE(head->content() == ruvia::http_request_content_indication::no_content);

    const auto request = head->build_request();
    EXPECT_TRUE(request.method() == "GET");
    EXPECT_TRUE(request.known_method() == ruvia::http_known_method::get);
    EXPECT_TRUE(request.protocol_version() == ruvia::http_protocol_version::http3);
    EXPECT_TRUE(request.target_form() == ruvia::http_request_target_form::http3);
    EXPECT_TRUE(request.target() == "/search?q=h3&page=2");
    EXPECT_TRUE(request.path() == "/search");
    EXPECT_TRUE(request.query_string() == "q=h3&page=2");
    EXPECT_TRUE(request.last_raw_query_value("page") == std::string_view("2"));
    EXPECT_TRUE(request.scheme() == "https");
    EXPECT_TRUE(request.authority() == "example.test");
    EXPECT_TRUE(request.header("host") == std::string_view("example.test"));
    EXPECT_TRUE(request.header("accept") == std::string_view("text/html"));
    EXPECT_TRUE(request.header("cookie") == std::string_view("session=abc; theme=dark"));
    EXPECT_TRUE(request.cookie("session") == std::string_view("abc"));
    EXPECT_TRUE(request.cookie("theme") == std::string_view("dark"));
    EXPECT_TRUE(request.body().empty());
}

TEST(Ruvia, http3_request_head_keeps_cookie_crumbs_after_moving) {
    const std::string long_cookie = "session=" + std::string(128, 'x');
    const std::string long_joined = long_cookie + "; b=2";
    struct cookie_case final {
        std::array<std::string_view, 3> crumbs_;
        std::string_view expected_;
    };
    const std::array cases{
        cookie_case{{"", "", ""}, ""},
        cookie_case{{"", long_cookie, ""}, long_cookie},
        cookie_case{{long_cookie, "", "b=2"}, long_joined},
        cookie_case{{"", "a=1", "b=2"}, "a=1; b=2"},
        cookie_case{{"a=1", "", "a=2"}, "a=1; a=2"},
        cookie_case{{"a=1", "b=2", ""}, "a=1; b=2"},
    };
    for (const auto& test_case : cases) {
        SCOPED_TRACE(test_case.expected_);
        {
            std::optional<ruvia::http_stream_request_head_event> head;
            {
                http3_peers peers;
                ASSERT_TRUE(peers.bind());
                const std::array fields{
                    http3_wire_field{":method", "GET"},
                    http3_wire_field{":scheme", "https"},
                    http3_wire_field{":authority", "example.test"},
                    http3_wire_field{":path", "/"},
                    http3_wire_field{"cookie", test_case.crumbs_[0]},
                    http3_wire_field{"cookie", test_case.crumbs_[1]},
                    http3_wire_field{"cookie", test_case.crumbs_[2]},
                };
                auto received = receive_request(peers, fields, true);
                ASSERT_TRUE(received.head_.has_value());
                head.emplace(std::move(*received.head_));
            }
            // The head outlives the connection that produced it.
            const auto request = head->build_request();
            if (test_case.expected_.empty()) {
                EXPECT_TRUE(!request.header("cookie").has_value());
            } else {
                EXPECT_TRUE(request.header("cookie") == test_case.expected_);
            }
        }
    }
}

TEST(Ruvia, http3_request_head_keeps_wide_fields_and_host_past_64_kib) {
    http3_peers peers({.max_field_section_size_ = 2 * ruvia::max_http_header_bytes});
    ASSERT_TRUE(peers.bind());
    const std::string name(256, 'n');
    const auto prefix = std::string_view(name).substr(0, 255);
    const std::string value(ruvia::max_http_header_bytes, 'v');
    const std::array fields{
        http3_wire_field{":method", "GET"},
        http3_wire_field{":scheme", "https"},
        http3_wire_field{":path", "/"},
        http3_wire_field{prefix, prefix},
        http3_wire_field{name, ""},
        http3_wire_field{"x-large", value},
        http3_wire_field{"host", "example.test"},
        http3_wire_field{"x-last", "end"},
    };
    const auto received = receive_request(peers, fields, true);
    ASSERT_TRUE(received.head_);
    const auto request = received.head_->build_request();
    EXPECT_EQ(request.header(prefix), prefix);
    EXPECT_EQ(request.header(name), "");
    EXPECT_EQ(request.header("x-large"), value);
    EXPECT_EQ(request.authority(), "example.test");
    EXPECT_EQ(request.header("x-last"), "end");
}

TEST(Ruvia, http3_request_head_bounds_single_and_joined_cookie_values) {
    for (const bool split : {false, true}) {
        for (const std::size_t excess : {std::size_t{0}, std::size_t{1}}) {
            SCOPED_TRACE(split);
            SCOPED_TRACE(excess);
            // The field section limit stays above the per-field bound.
            http3_peers peers({.max_field_section_size_ = 4 * ruvia::max_http_header_bytes});
            ASSERT_TRUE(peers.bind());
            const std::string first = "a=" + std::string(ruvia::max_http_header_bytes - 2 - (split ? 5 : 0) + excess, 'x');
            std::vector<http3_wire_field> fields{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"cookie", first}};
            if (split) {
                fields.push_back({"cookie", "b=2"});
            }
            const auto received = receive_request(peers, fields, true);
            if (excess != 0 && !split) {
                // nghttp3's QPACK decoder refuses a single value above 64 KiB
                // as a connection error before the codec sees the field.
                EXPECT_EQ(received.result_.status_, ruvia::http3_transport_status::protocol_error);
                EXPECT_FALSE(received.log_.names_message(0));
            } else if (excess != 0) {
                EXPECT_TRUE(rejected(received, peers.server_));
                EXPECT_TRUE(has_local_message_error(received.log_, 0));
            } else {
                ASSERT_TRUE(received.head_.has_value());
                const auto request = received.head_->build_request();
                EXPECT_TRUE(request.header("cookie") == first + (split ? "; b=2" : ""));
            }
        }
    }
}

// RFC 9114 §4.4: CONNECT carries only :method and :authority, and its target
// is the authority form.
TEST(Ruvia, http3_request_head_parses_connect_authority_target) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    ASSERT_EQ(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "proxy.test:443"}), ruvia::http_submit_status::accepted);
    std::optional<ruvia::http_stream_request_head_event> head;
    ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
        if (auto* received = event.request_head()) {
            head.emplace(std::move(*received));
        }
    }));
    ASSERT_TRUE(head.has_value());
    EXPECT_TRUE(head->connect());
    EXPECT_FALSE(head->stream_ended());
    EXPECT_TRUE(head->authority() == "proxy.test:443");
    EXPECT_TRUE(head->scheme().empty());
    EXPECT_TRUE(head->path().empty());

    const auto request = head->build_request("tunnel");
    EXPECT_TRUE(request.known_method() == ruvia::http_known_method::connect);
    EXPECT_TRUE(request.protocol_version() == ruvia::http_protocol_version::http3);
    EXPECT_TRUE(request.target() == "proxy.test:443");
    EXPECT_TRUE(request.authority() == "proxy.test:443");
    EXPECT_TRUE(request.query_string().empty());
    EXPECT_TRUE(request.body() == "tunnel");

    // A CONNECT that names a scheme or path, or lacks its authority, is malformed.
    EXPECT_TRUE(!parses({{":method", "CONNECT"}, {":scheme", "https"}, {":authority", "proxy.test:443"}}, false));
    EXPECT_TRUE(!parses({{":method", "CONNECT"}, {":authority", "proxy.test:443"}, {":path", "/"}}, false));
    EXPECT_TRUE(!parses({{":method", "CONNECT"}}, false));
    EXPECT_TRUE(!parses({{":method", "CONNECT"}, {":authority", "proxy.test"}}, false));
    EXPECT_TRUE(!parses({{":method", "CONNECT"}, {":authority", ":443"}}, false));
    EXPECT_TRUE(!parses({{":method", "CONNECT"}, {":authority", "user@proxy.test:443"}}, false));
}

TEST(Ruvia, http3_request_head_rejects_authority_and_host_disagreement) {
    EXPECT_TRUE(parses({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"host", "example.test"}}));
    EXPECT_TRUE(!parses({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"host", "other.test"}}));
}

// The asterisk form names the server itself and exists only for OPTIONS.
TEST(Ruvia, http3_request_head_rejects_asterisk_path_outside_options) {
    EXPECT_TRUE(parses({{":method", "OPTIONS"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "*"}}));
    EXPECT_TRUE(!parses({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "*"}}));
}

// The connection answers a request its own validation rejects (nghttp3
// accepts both heads below) with H3_MESSAGE_ERROR on that stream alone (RFC 9114 §4.1.2): local
// STOP_SENDING and RESET_STREAM, no message event, and the connection keeps
// serving other streams.
TEST(Ruvia, http3_server_resets_only_the_stream_of_a_semantically_malformed_request) {
    const std::array<std::vector<http3_wire_field>, 2> malformed{{
        {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"host", "other.test"}},
        {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/%zz"}},
    }};
    for (const auto& fields : malformed) {
        http3_peers peers;
        ASSERT_TRUE(peers.bind());
        const auto received = receive_request(peers, fields, false);
        EXPECT_EQ(received.result_.status_, ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(has_local_message_error(received.log_, 0));
        EXPECT_FALSE(received.head_.has_value());
        EXPECT_EQ(received.log_.sequence_, std::string("TT"));
        EXPECT_FALSE(peers.server_.connection_error().has_value());
        // Content and the end of the rejected stream stay unpublished.
        std::string tail;
        append_http3_wire_frame(tail, 0, "late");
        http3_event_log late;
        EXPECT_EQ(receive_http3_wire(peers.server_, 0, tail, true, peers.timestamp_, late).status_, ruvia::http3_transport_status::accepted);
        EXPECT_FALSE(late.names_message(0));
        const std::array valid{
            http3_wire_field{":method", "GET"},
            http3_wire_field{":scheme", "https"},
            http3_wire_field{":authority", "example.test"},
            http3_wire_field{":path", "/"},
        };
        const auto next = receive_request(peers, valid, true, 4);
        ASSERT_TRUE(next.head_.has_value());
        EXPECT_EQ(next.head_->stream_id(), 4);
        EXPECT_TRUE(next.log_.ended(4));
    }
}

// RFC 9114 §4.3.1: an https request needs :authority or Host.
TEST(Ruvia, http3_request_head_requires_authority_or_host_for_https) {
    EXPECT_TRUE(!parses({{":method", "GET"}, {":scheme", "https"}, {":path", "/"}}));
    EXPECT_FALSE(parses({{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {"host", ""}}));

    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    const std::array fields{
        http3_wire_field{":method", "GET"},
        http3_wire_field{":scheme", "https"},
        http3_wire_field{":path", "/"},
        http3_wire_field{"host", "example.test"},
    };
    const auto received = receive_request(peers, fields, true);
    ASSERT_TRUE(received.head_.has_value());
    const auto request = received.head_->build_request();
    EXPECT_TRUE(request.authority() == "example.test");
    EXPECT_TRUE(request.header("host") == std::string_view("example.test"));
}

// A HEADERS frame that ended the stream carries no content, so a nonzero
// Content-Length contradicts the framing.
TEST(Ruvia, http3_request_head_rejects_content_length_on_ended_stream) {
    const field_list fields{{":method", "POST"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/upload"}, {"content-length", "5"}};
    EXPECT_TRUE(!parses(fields, true));
    EXPECT_TRUE(parses(fields, false));
    EXPECT_TRUE(parses({{":method", "POST"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/upload"}, {"content-length", "0"}}, true));

    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    const auto received = receive_request(peers, std::span(fields.begin(), fields.size()), false);
    ASSERT_TRUE(received.head_.has_value());
    EXPECT_TRUE(received.head_->declared_content_length() == std::optional<std::uint64_t>(5));
    EXPECT_TRUE(received.head_->content() == ruvia::http_request_content_indication::will_follow);
}

TEST(Ruvia, http3_request_head_rejects_invalid_fields) {
    const auto with_field = [](std::string_view name, std::string_view value) {
        return parses({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {name, value}});
    };
    EXPECT_TRUE(with_field("x-trace", "valid value"));
    // RFC 9114 §4.2: uppercase names and connection-specific fields are malformed.
    EXPECT_TRUE(!with_field("X-Trace", "value"));
    EXPECT_TRUE(!with_field("connection", "keep-alive"));
    EXPECT_TRUE(!with_field("transfer-encoding", "chunked"));
    // Pseudo-header fields after a regular field, or unknown ones, are malformed.
    EXPECT_TRUE(!parses({{":method", "GET"}, {":scheme", "https"}, {"accept", "*/*"}, {":authority", "example.test"}, {":path", "/"}}));
    EXPECT_TRUE(!parses({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {":status", "200"}}));
}

// RFC 9110 §10.1.1: 100-continue is answered only when content follows; an
// unknown expectation is refused under the reject policy.
TEST(Ruvia, http3_request_head_plans_expectations) {
    const field_list continue_with_content{{":method", "PUT"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/object"}, {"content-length", "10"}, {"expect", "100-continue"}};
    EXPECT_TRUE(expectation_plan(continue_with_content, false, ruvia::http_unsupported_expectation_policy::reject) == ruvia::http_server_expectation_plan::send_continue);

    const field_list continue_without_content{{":method", "PUT"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/object"}, {"expect", "100-continue"}};
    EXPECT_TRUE(expectation_plan(continue_without_content, true, ruvia::http_unsupported_expectation_policy::reject) == ruvia::http_server_expectation_plan::no_action);

    const field_list unknown{{":method", "PUT"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/object"}, {"content-length", "10"}, {"expect", "x-unknown-expectation"}};
    EXPECT_TRUE(expectation_plan(unknown, false, ruvia::http_unsupported_expectation_policy::reject) == ruvia::http_server_expectation_plan::reject_unsupported);
    EXPECT_TRUE(expectation_plan(unknown, false, ruvia::http_unsupported_expectation_policy::ignore) == ruvia::http_server_expectation_plan::no_action);
}

TEST(Ruvia, http3_request_head_enforces_materialized_field_count_limit) {
    // Host synthesis and a nonempty Cookie each consume one materialized field.
    for (const bool with_cookie : {false, true}) {
        const auto regular_limit = ruvia::max_http_header_fields - 1 - static_cast<std::size_t>(with_cookie);
        for (const std::size_t regular_count : {regular_limit, regular_limit + 1}) {
            SCOPED_TRACE(regular_count);
            http3_peers peers;
            ASSERT_TRUE(peers.bind());
            std::vector<http3_wire_field> fields{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}};
            fields.resize(fields.size() + regular_count, {"x-field", "v"});
            if (with_cookie) {
                fields.push_back({"cookie", "a=1"});
            }
            const auto received = receive_request(peers, fields, true);
            if (regular_count == regular_limit) {
                ASSERT_TRUE(received.head_.has_value());
                const auto request = received.head_->build_request();
                EXPECT_EQ(request.headers().size(), ruvia::max_http_header_fields);
            } else {
                EXPECT_TRUE(rejected(received, peers.server_));
            }
        }
    }
}

TEST(Ruvia, http3_regular_request_submission_rejects_invalid_heads_without_consuming_stream_ids) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    const ruvia::http_request_head_view valid{.authority_ = "example.test", .target_ = "/search?q=h3"};
    auto invalid = valid;
    invalid.method_ = "GET\r\n";
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    invalid = valid;
    invalid.method_ = "CONNECT";
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    invalid = valid;
    invalid.scheme_ = "1https";
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    invalid = valid;
    invalid.authority_ = "user@example.test";
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    invalid = valid;
    invalid.target_ = "https://other.test/resource";
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    invalid = valid;
    invalid.method_ = "TRACE";
    invalid.content_ = ruvia::http_request_content_plan::known_length(1);
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    constexpr std::array forbidden_fields{ruvia::http_header_view{"Connection", "close"}};
    invalid = valid;
    invalid.headers_ = forbidden_fields;
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    constexpr std::array pseudo_fields{ruvia::http_header_view{":path", "/injected"}};
    invalid.headers_ = pseudo_fields;
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    std::vector<ruvia::http_header_view> fields{{"cookie", "a=1"}, {"cookie", "b=2"}};
    fields.resize(fields.size() + ruvia::max_http_header_fields - 1, {"x-note", "value"});
    invalid.headers_ = fields;
    EXPECT_EQ(peers.client_.submit_request_head(0, invalid), ruvia::http_submit_status::invalid_message);
    fields.pop_back();
    auto at_limit = valid;
    at_limit.headers_ = fields;
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.headers_.empty());
    ASSERT_EQ(peers.client_.submit_request_head(0, at_limit), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_EQ(server.headers_.size(), std::size_t{1});
    EXPECT_TRUE(server.headers_[0].field(":method") == "GET");
    EXPECT_TRUE(server.headers_[0].field(":authority") == "example.test");
    EXPECT_TRUE(server.headers_[0].field(":path") == "/search?q=h3");
    EXPECT_EQ(server.headers_[0].field("host"), "example.test");
    EXPECT_EQ(server.headers_[0].field("cookie"), "a=1; b=2");
    EXPECT_TRUE(server.ended(0));
}

TEST(Ruvia, http3_all_request_head_forms_obey_local_and_negotiated_section_budgets) {
    for (const bool local_limit : {false, true}) {
        SCOPED_TRACE(local_limit);
        ruvia::http3_server_options server_options;
        server_options.enable_connect_protocol_ = true;
        ruvia::http3_client_options client_options;
        if (local_limit) {
            client_options.max_field_section_size_ = 512;
        } else {
            server_options.max_field_section_size_ = 512;
        }
        http3_peers peers(server_options, client_options);
        ASSERT_TRUE(peers.bind());
        http3_event_log client;
        ASSERT_TRUE(peers.to_client(client));
        const std::string large_value(1024, 'x');
        const std::array oversized{ruvia::http_header_view{"x-large", large_value}};
        ruvia::http_request_head_view ordinary{.authority_ = "example.test", .headers_ = oversized};
        ruvia::http_request_head_view connect{.method_ = "CONNECT", .authority_ = "example.test:443", .headers_ = oversized};
        ruvia::http_request_head_view extended{.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "example.test", .target_ = "/ws", .headers_ = oversized};
        EXPECT_TRUE(peers.client_.submit_request_head(0, ordinary) == ruvia::http_submit_status::invalid_message);
        EXPECT_TRUE(peers.client_.submit_request_head(4, connect) == ruvia::http_submit_status::invalid_message);
        EXPECT_TRUE(peers.client_.submit_request_head(8, extended) == ruvia::http_submit_status::invalid_message);
        http3_event_log server;
        ASSERT_TRUE(peers.to_server(server));
        EXPECT_TRUE(server.headers_.empty());
        ordinary.headers_ = std::span<const ruvia::http_header_view>{};
        connect.headers_ = std::span<const ruvia::http_header_view>{};
        extended.headers_ = std::span<const ruvia::http_header_view>{};
        ASSERT_TRUE(peers.client_.submit_request_head(0, ordinary) == ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.client_.submit_request_head(4, connect) == ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.client_.submit_request_head(8, extended) == ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_server(server));
        ASSERT_EQ(server.headers_.size(), std::size_t{3});
        EXPECT_TRUE(server.ended(0));
        EXPECT_FALSE(server.ended(4));
        EXPECT_FALSE(server.ended(8));
        EXPECT_TRUE(server.headers_[1].field(":method") == "CONNECT");
        EXPECT_TRUE(server.headers_[1].field(":authority") == "example.test:443");
        EXPECT_FALSE(server.headers_[1].field(":scheme").has_value());
        EXPECT_FALSE(server.headers_[1].field(":path").has_value());
        EXPECT_TRUE(server.headers_[2].field(":protocol") == "connect-udp");
        EXPECT_TRUE(server.headers_[2].field(":path") == "/ws");
    }
}

TEST(Ruvia, http3_connect_request_submission_validates_authority_and_preserves_tunnel_bytes) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    for (const std::string_view authority : {"example.test", ":443", "user@example.test:443", "example.test:99999"}) {
        SCOPED_TRACE(authority);
        EXPECT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = authority}) == ruvia::http_submit_status::invalid_message);
    }
    constexpr std::array framing{ruvia::http_header_view{"Content-Length", "3"}};
    EXPECT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "example.test:443", .headers_ = framing}) == ruvia::http_submit_status::invalid_message);
    ASSERT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "example.test:443"}) == ruvia::http_submit_status::accepted);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    ruvia::http_response accepted;
    ASSERT_EQ(peers.server_.submit_connect_response_head(0, accepted), ruvia::http_submit_status::accepted);
    EXPECT_EQ(peers.server_.submit_connect_response_head(0, accepted), ruvia::http_submit_status::invalid_state);
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(peers.client_.submit_data(0, "tunnel").consumed_bytes_, std::size_t{6});
    ASSERT_TRUE(peers.client_.finish_stream(0) == ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server([&](const ruvia::http3_event& event) {
        server(event);
        if (const auto* data = event.data()) {
            EXPECT_EQ(data->kind(), ruvia::http_stream_data_kind::tunnel);
        }
    }));
    ASSERT_EQ(server.headers_.size(), std::size_t{1});
    EXPECT_TRUE(server.headers_[0].field(":authority") == "example.test:443");
    EXPECT_FALSE(server.headers_[0].field("content-length").has_value());
    EXPECT_EQ(server.data(0), "tunnel");
    EXPECT_TRUE(server.tunnel_ended(0));
    EXPECT_FALSE(server.ended(0));
}

TEST(Ruvia, http3_extended_connect_request_submission_requires_negotiation_and_valid_fields) {
    ruvia::http_request_head_view request{.method_ = "CONNECT", .protocol_ = "websocket", .authority_ = "example.test", .target_ = "/ws"};
    {
        http3_peers peers;
        ASSERT_TRUE(peers.bind());
        http3_event_log client;
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_TRUE(peers.client_.submit_request_head(0, request) == ruvia::http_submit_status::peer_capability_unavailable);
    }
    http3_peers peers({.enable_connect_protocol_ = true});
    ASSERT_TRUE(peers.bind());
    EXPECT_TRUE(peers.client_.submit_request_head(0, request) == ruvia::http_submit_status::peer_settings_pending);
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    auto invalid = request;
    invalid.protocol_ = "bad protocol";
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    invalid = request;
    invalid.target_ = "https://other.test/ws";
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    invalid = request;
    invalid.scheme_ = "1https";
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    constexpr std::array fields{ruvia::http_header_view{"Sec-WebSocket-Version", "13"}};
    request.headers_ = fields;
    ASSERT_TRUE(peers.client_.submit_request_head(0, request) == ruvia::http_submit_status::accepted);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_EQ(server.headers_.size(), std::size_t{1});
    EXPECT_TRUE(server.headers_[0].field(":method") == "CONNECT");
    EXPECT_TRUE(server.headers_[0].field(":protocol") == "websocket");
    EXPECT_TRUE(server.headers_[0].field("sec-websocket-version") == "13");
    EXPECT_FALSE(server.ended(0));
}

TEST(Ruvia, http3_extended_connect_negotiation_only_gates_its_own_tunnel_stream) {
    constexpr ruvia::http_stream_id ordinary_stream = 0;
    constexpr ruvia::http_stream_id tunnel_stream = 4;
    constexpr std::array fields{ruvia::http_header_view{"capsule-protocol", "?1"}};
    const ruvia::http_request_head_view tunnel{
        .method_ = "CONNECT",
        .protocol_ = "connect-udp",
        .authority_ = "proxy.example.test",
        .target_ = "/.well-known/masque/udp/echo.example.test/443/",
        .headers_ = fields,
    };
    http3_peers peers({.enable_connect_protocol_ = true});
    ASSERT_TRUE(peers.bind());

    // Server SETTINGS are still in flight. The ordinary request can proceed.
    EXPECT_EQ(peers.client_.submit_request_head(tunnel_stream, tunnel), ruvia::http_submit_status::peer_settings_pending);
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(ordinary_stream, get_request_head, true, server));
    ASSERT_EQ(server.headers_.size(), std::size_t{1});
    EXPECT_TRUE(server.ended(ordinary_stream));
    EXPECT_FALSE(server.names_message(tunnel_stream));

    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(peers.client_.submit_request_head(tunnel_stream, tunnel), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_EQ(server.headers_.size(), std::size_t{2});
    const auto& head = server.headers_.back();
    EXPECT_EQ(head.stream_id_, tunnel_stream);
    EXPECT_EQ(head.field(":method"), "CONNECT");
    EXPECT_EQ(head.field(":protocol"), "connect-udp");
    EXPECT_EQ(head.field(":scheme"), "https");
    EXPECT_EQ(head.field(":authority"), "proxy.example.test");
    EXPECT_EQ(head.field(":path"), "/.well-known/masque/udp/echo.example.test/443/");
    EXPECT_EQ(head.field("capsule-protocol"), "?1");
    EXPECT_FALSE(server.ended(tunnel_stream));

    // A non-200 success accepts the tunnel without affecting the ordinary
    // response on the other stream.
    ASSERT_TRUE(submit_no_content_response(peers.server_, ordinary_stream).has_value());
    ruvia::http_response accepted;
    accepted.status(ruvia::http_status::created);
    accepted.header("Capsule-Protocol", "?1");
    ASSERT_EQ(peers.server_.submit_connect_response_head(tunnel_stream, accepted), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.headers_.size(), std::size_t{2});
    const auto response = std::ranges::find(client.headers_, tunnel_stream, &http3_headers_record::stream_id_);
    ASSERT_NE(response, client.headers_.end());
    ASSERT_TRUE(response->status_.has_value());
    EXPECT_EQ(response->status_->status(), ruvia::http_status::created);
    EXPECT_EQ(response->field("capsule-protocol"), "?1");
    EXPECT_FALSE(response->field("content-length").has_value());
    EXPECT_TRUE(client.ended(ordinary_stream));
    EXPECT_FALSE(client.ended(tunnel_stream));

    // DATAGRAM capsules: type 0, length 5, context ID 0 and the UDP payload.
    constexpr std::string_view ping("\x00\x05\x00ping", 7);
    constexpr std::string_view pong("\x00\x05\x00pong", 7);
    ASSERT_EQ(peers.client_.submit_data(tunnel_stream, ping).consumed_bytes_, ping.size());
    ASSERT_TRUE(peers.to_server([&](const ruvia::http3_event& event) {
        if (const auto* data = event.data()) {
            EXPECT_EQ(data->kind(), ruvia::http_stream_data_kind::tunnel);
        }
        server(event);
    }));
    EXPECT_EQ(server.data(tunnel_stream), ping);
    EXPECT_FALSE(server.tunnel_ended(tunnel_stream));

    ASSERT_EQ(peers.server_.submit_data(tunnel_stream, pong).consumed_bytes_, pong.size());
    ASSERT_EQ(peers.server_.finish_stream(tunnel_stream), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client([&](const ruvia::http3_event& event) {
        if (const auto* data = event.data()) {
            EXPECT_EQ(data->kind(), ruvia::http_stream_data_kind::tunnel);
        }
        client(event);
    }));
    EXPECT_EQ(client.data(tunnel_stream), pong);
    EXPECT_TRUE(client.tunnel_ended(tunnel_stream));
    EXPECT_FALSE(server.tunnel_ended(tunnel_stream));
    ASSERT_EQ(peers.client_.finish_stream(tunnel_stream), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.tunnel_ended(tunnel_stream));
}

TEST(Ruvia, http3_duplicate_request_preserves_live_upload_after_another_stream_retires) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    constexpr ruvia::http_stream_id upload_id = 32;
    for (ruvia::http_stream_id id = 0; id < upload_id; id += 4) {
        ASSERT_EQ(peers.client_.submit_request_head(id, get_request_head), ruvia::http_submit_status::accepted);
    }
    constexpr std::array headers{ruvia::http_header_view{"Content-Type", "application/octet-stream"}};
    const ruvia::http_request_head_view upload{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .headers_ = headers, .content_ = ruvia::http_request_content_plan::streaming(6)};
    ASSERT_EQ(peers.client_.submit_request_head(upload_id, upload), ruvia::http_submit_status::accepted);
    EXPECT_EQ(peers.client_.submit_request_head(upload_id, upload), ruvia::http_submit_status::invalid_state);
    ASSERT_EQ(peers.client_.submit_data(upload_id, "abc").consumed_bytes_, 3U);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(upload_id), "abc");

    ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_TRUE(client.ended(0));
    ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);

    EXPECT_EQ(peers.client_.submit_request_head(upload_id, upload), ruvia::http_submit_status::invalid_state);
    constexpr ruvia::http_stream_id next_id = upload_id + 4;
    ASSERT_EQ(peers.client_.submit_request_head(next_id, get_request_head), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_data(upload_id, "def").consumed_bytes_, 3U);
    ASSERT_EQ(peers.client_.finish_stream(upload_id), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(upload_id), "abcdef");
    EXPECT_TRUE(server.ended(upload_id));
    EXPECT_TRUE(server.ended(next_id));
}

TEST(Ruvia, http3_expect_continue_gates_data_and_fin_until_the_peer_answers) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    const ruvia::http_request_head_view upload{
        .method_ = "POST",
        .authority_ = "example.test",
        .target_ = "/upload",
        .content_ = ruvia::http_request_content_plan::streaming(4),
        .expectation_ = ruvia::http_client_request_expectation::continue_,
    };
    ASSERT_EQ(peers.client_.submit_request_head(0, upload), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_request_head(4, upload), ruvia::http_submit_status::accepted);
    const auto pending = peers.client_.submit_data(0, "held");
    EXPECT_EQ(pending.status_, ruvia::http_data_submit_status::expectation_pending);
    EXPECT_EQ(pending.consumed_bytes_, std::size_t{0});
    EXPECT_THROW((void)peers.client_.finish_stream(0), std::logic_error);

    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.data(0).empty());
    EXPECT_FALSE(server.ended(0));
    ASSERT_EQ(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::continue_)), ruvia::http_submit_status::accepted);
    ruvia::http_response rejection;
    rejection.status(ruvia::http_status::expectation_failed);
    const auto rejection_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::post, rejection);
    ASSERT_TRUE(peers.server_.submit_response_head(4, rejection, rejection_plan).has_value());
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));

    EXPECT_EQ(peers.client_.available_output_bytes(4), 0U);
    EXPECT_EQ(peers.client_.submit_data(4, "late").status_, ruvia::http_data_submit_status::closed);
    EXPECT_EQ(peers.client_.finish_stream(4), ruvia::http_finish_status::closed);
    ASSERT_EQ(peers.client_.submit_data(0, "body").consumed_bytes_, std::size_t{4});
    ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(0), "body");
    EXPECT_TRUE(server.ended(0));
}

TEST(Ruvia, http3_typed_streaming_request_sends_validated_trailers_after_exact_content_length) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    constexpr std::array headers{ruvia::http_header_view{"Content-Type", "application/octet-stream"}};
    ASSERT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .headers_ = headers, .content_ = ruvia::http_request_content_plan::streaming(3)}) == ruvia::http_submit_status::accepted);
    constexpr std::array trailers{
        ruvia::http_header_view{"X-Checksum", "sha-256=abc"},
        ruvia::http_header_view{"Server-Timing", "db;dur=5"},
    };
    // Content short of the declared length rejects the trailers as a value.
    EXPECT_TRUE(peers.client_.finish_request(0, trailers) == ruvia::http_finish_status::invalid_message);
    EXPECT_EQ(peers.client_.submit_data(0, "abc").consumed_bytes_, std::size_t{3});
    for (const std::string_view name : {":path", "Content-Length", "Connection", "Host"}) {
        SCOPED_TRACE(name);
        const std::array invalid{ruvia::http_header_view{name, "invalid"}};
        EXPECT_TRUE(peers.client_.finish_request(0, invalid) == ruvia::http_finish_status::invalid_message);
    }
    ASSERT_TRUE(peers.client_.finish_request(0, trailers) == ruvia::http_finish_status::accepted);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_EQ(server.headers_.size(), std::size_t{1});
    EXPECT_TRUE(server.headers_[0].field("content-length") == "3");
    EXPECT_EQ(server.data(0), "abc");
    // The server receives the decoded trailer section with the message end.
    const auto* end = server.end(0);
    ASSERT_NE(end, nullptr);
    EXPECT_EQ(end->trailers_.size(), std::size_t{2});
    EXPECT_TRUE(end->field("x-checksum") == "sha-256=abc");
    EXPECT_TRUE(end->field("server-timing") == "db;dur=5");
    EXPECT_EQ(server.sequence_, "HDE");
}

TEST(Ruvia, http3_zero_length_request_and_response_deliver_trailers_without_data) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    constexpr std::string_view empty_digest = "sha-256=:47DEQpj8HBSa+/TImW+5JCeuQeRkm5NMpJWZG3hSuFU=:";
    constexpr std::array headers{
        ruvia::http_header_view{"Trailer", "Content-Digest"},
        ruvia::http_header_view{"TE", "trailers"},
    };
    constexpr std::array trailers{ruvia::http_header_view{"Content-Digest", empty_digest}};
    const ruvia::http_request_head_view upload{
        .method_ = "POST",
        .authority_ = "example.test",
        .target_ = "/upload",
        .headers_ = headers,
        .content_ = ruvia::http_request_content_plan::streaming(0),
    };
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, upload, false, server));
    ASSERT_EQ(server.sequence_, "H");
    EXPECT_EQ(server.headers_.front().field("content-length"), "0");
    EXPECT_EQ(server.headers_.front().field("trailer"), "Content-Digest");
    ASSERT_EQ(peers.client_.finish_request(0, trailers), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_EQ(server.sequence_, "HE");
    EXPECT_EQ(server.ends_.front().field("content-digest"), empty_digest);

    ruvia::http_response response;
    response.header("Content-Length", "0");
    response.header("Trailer", "Content-Digest");
    ASSERT_TRUE(peers.server_.submit_streaming_response_head(0, std::move(response), ruvia::http_response_trailer_intent::present).has_value());
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "H");
    EXPECT_EQ(client.headers_.front().field("content-length"), "0");
    EXPECT_EQ(client.headers_.front().field("trailer"), "Content-Digest");
    ASSERT_EQ(peers.server_.finish_response(0, ruvia::validate_http_response_trailers(trailers)), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "HE");
    EXPECT_EQ(client.ends_.front().field("content-digest"), empty_digest);
}

TEST(Ruvia, http3_typed_connect_can_advertise_trailers_for_a_non_2xx_response) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    constexpr std::array fields{ruvia::http_header_view{"TE", "trailers"}};
    const ruvia::http_request_head_view request{.method_ = "CONNECT", .authority_ = "example.test:443", .headers_ = fields};
    http3_event_log server;
    ASSERT_EQ(peers.client_.submit_request_head(0, request), ruvia::http_submit_status::accepted);
    EXPECT_EQ(peers.client_.submit_data(0, {}).status_, ruvia::http_data_submit_status::complete);
    EXPECT_THROW((void)peers.client_.submit_data(0, "pending"), std::logic_error);
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_EQ(server.sequence_, "H");
    EXPECT_EQ(server.headers_.front().field("te"), "trailers");
    ASSERT_EQ(peers.client_.submit_data(0, {}, ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);

    constexpr std::string_view digest = "sha-256=:47DEQpj8HBSa+/TImW+5JCeuQeRkm5NMpJWZG3hSuFU=:";
    constexpr std::array trailers{ruvia::http_header_view{"Content-Digest", digest}};
    ruvia::http_response response;
    response.status(ruvia::http_status::forbidden);
    response.header("Content-Length", "0");
    response.header("Trailer", "Content-Digest");
    ASSERT_TRUE(peers.server_.submit_streaming_response_head(0, std::move(response), ruvia::http_response_trailer_intent::present).has_value());
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.sequence_, "H");
    EXPECT_FALSE(server.ended(0));
    EXPECT_FALSE(server.tunnel_ended(0));
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "H");
    EXPECT_EQ(client.headers_.front().status_->value(), 403);
    EXPECT_EQ(client.headers_.front().field("trailer"), "Content-Digest");
    ASSERT_EQ(peers.server_.finish_response(0, ruvia::validate_http_response_trailers(trailers)), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "HE");
    EXPECT_EQ(client.ends_.front().field("content-digest"), digest);
}

TEST(Ruvia, http3_rejected_connect_rejects_client_trailers_and_omits_message_end_on_fin) {
    // Stream 0: DATA and FIN after a 403 rejection are discarded without
    // emitting either message_end or tunnel_end.
    {
        http3_peers peers;
        ASSERT_TRUE(peers.bind());
        const ruvia::http_request_head_view connect_request{.method_ = "CONNECT", .authority_ = "example.test:443"};
        ASSERT_EQ(peers.client_.submit_request_head(0, connect_request), ruvia::http_submit_status::accepted);
        http3_event_log server;
        ASSERT_TRUE(peers.to_server(server));
        ASSERT_EQ(server.sequence_, "H");

        ruvia::http_response forbidden;
        forbidden.status(ruvia::http_status::forbidden);
        const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::connect, forbidden);
        ASSERT_TRUE(peers.server_.submit_response_head(0, forbidden, plan).has_value());

        std::string data_wire;
        append_http3_wire_frame(data_wire, 0, "discarded");
        ASSERT_EQ(receive_http3_wire(peers.server_, 0, data_wire, true, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(server.data(0).empty());
        EXPECT_FALSE(server.ended(0));
        EXPECT_FALSE(server.tunnel_ended(0));
        EXPECT_EQ(server.sequence_, "H");
        EXPECT_FALSE(peers.server_.connection_error().has_value());
    }

    // Client trailers on a rejected CONNECT stream (with or without FIN) are
    // rejected as protocol errors (RFC 9114 §4.1 H3_FRAME_UNEXPECTED) and
    // never emit message_end or tunnel_end.
    for (const bool with_fin : {false, true}) {
        SCOPED_TRACE(with_fin);
        http3_peers peers;
        ASSERT_TRUE(peers.bind());
        const ruvia::http_request_head_view connect_request{.method_ = "CONNECT", .authority_ = "example.test:443"};
        ASSERT_EQ(peers.client_.submit_request_head(0, connect_request), ruvia::http_submit_status::accepted);
        http3_event_log server;
        ASSERT_TRUE(peers.to_server(server));
        ASSERT_EQ(server.sequence_, "H");

        ruvia::http_response forbidden;
        forbidden.status(ruvia::http_status::forbidden);
        const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::connect, forbidden);
        ASSERT_TRUE(peers.server_.submit_response_head(0, forbidden, plan).has_value());

        std::string trailer_wire;
        append_http3_wire_headers(trailer_wire, {{"x-checksum", "abc"}});
        const auto result = receive_http3_wire(peers.server_, 0, trailer_wire, with_fin, peers.timestamp_, server);
        const bool rejected_by_transport = result.status_ == ruvia::http3_transport_status::protocol_error &&
            result.error_code_ == ruvia::http3_error_code::frame_unexpected &&
            peers.server_.connection_error() == ruvia::http3_error_code::frame_unexpected;
        const bool rejected_by_codec = result.status_ == ruvia::http3_transport_status::accepted && has_local_message_error(server, 0);
        EXPECT_TRUE(rejected_by_transport || rejected_by_codec);
        EXPECT_FALSE(server.ended(0));
        EXPECT_FALSE(server.tunnel_ended(0));
    }
}

TEST(Ruvia, http3_connect_rejects_nonzero_content_length_with_open_stream) {
    EXPECT_TRUE(parses(
        {
            {":method", "CONNECT"},
            {":authority", "example.test:443"},
            {"content-length", "0"},
        },
        false));
    EXPECT_FALSE(parses(
        {
            {":method", "CONNECT"},
            {":authority", "example.test:443"},
            {"content-length", "5"},
        },
        false));

    http3_peers peers({.enable_connect_protocol_ = true});
    ASSERT_TRUE(peers.bind());
    const std::array extended_nonzero{
        http3_wire_field{":method", "CONNECT"},
        http3_wire_field{":protocol", "connect-udp"},
        http3_wire_field{":scheme", "https"},
        http3_wire_field{":authority", "example.test"},
        http3_wire_field{":path", "/.well-known/masque/udp/192.0.2.1/443/"},
        http3_wire_field{"capsule-protocol", "?1"},
        http3_wire_field{"content-length", "5"},
    };
    const auto received = receive_request(peers, extended_nonzero, false);
    EXPECT_TRUE(rejected(received, peers.server_));
}

namespace {

constexpr ruvia::http_request_head_view head_request_head{.method_ = "HEAD", .authority_ = "example.test", .target_ = "/resource"};

template <typename error_type>
[[nodiscard]] bool throws_as(auto&& operation) {
    try {
        operation();
    } catch (const error_type&) {
        return true;
    } catch (...) {
        return false;
    }
    return false;
}

[[nodiscard]] bool rejected_with(const auto& result, ruvia::http_response_head_error error) {
    return !result && result.error() == error;
}

[[nodiscard]] ruvia::http3_transport_result receive_http3_wire_response(http3_peers& peers, ruvia::http_stream_id stream_id, std::string_view bytes, bool fin, http3_event_log& log) {
    return receive_http3_wire(peers.client_, stream_id, bytes, fin, peers.timestamp_, log);
}

}  // namespace

// RFC 9114 §4.1-§4.2: a buffered response becomes :status, lowercase regular
// fields, a generated Date and the planned Content-Length, followed by DATA.
TEST(Ruvia, http3_buffered_response_head_maps_status_fields_and_content_length) {
    http3_peers peers;
    EXPECT_TRUE(peers.bind());
    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));
    EXPECT_TRUE(request.ended(0));

    ruvia::http_response response;
    response.status(ruvia::http_status::ok);
    response.header("X-Trace-Id", "trace-7");
    response.body("hello world");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    EXPECT_TRUE(plan.send_body());
    EXPECT_EQ(plan.content_length(), std::uint64_t{11});

    const auto submitted = peers.server_.submit_response_head(0, response, plan, std::time_t{1'700'000'000});
    EXPECT_TRUE(submitted && submitted->content_length() == 11);
    // A second final head on the same stream is refused.
    EXPECT_TRUE(rejected_with(peers.server_.submit_response_head(0, response, plan, std::time_t{1'700'000'000}), ruvia::http_response_head_error::invalid_state));

    const auto data = peers.server_.submit_data(0, response.body());
    EXPECT_TRUE(data.status_ == ruvia::http_data_submit_status::complete);
    EXPECT_EQ(data.consumed_bytes_, std::size_t{11});
    EXPECT_TRUE(peers.server_.finish_stream(0) == ruvia::http_finish_status::accepted);

    http3_event_log client;
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.sequence_, std::string("HDE"));
    EXPECT_EQ(client.headers_.size(), std::size_t{1});
    if (client.headers_.size() != 1) {
        return;
    }
    const auto& head = client.headers_[0];
    EXPECT_TRUE(!head.stream_ended_);
    EXPECT_TRUE(head.status_ && head.status_->value() == 200);
    EXPECT_FALSE(head.field(":status").has_value());
    EXPECT_TRUE(head.field("x-trace-id") == std::string_view("trace-7"));
    EXPECT_TRUE(!head.field("X-Trace-Id").has_value());
    EXPECT_TRUE(head.field("content-length") == std::string_view("11"));
    const auto date = head.field("date");
    EXPECT_EQ(date, std::optional<std::string_view>("Tue, 14 Nov 2023 22:13:20 GMT"));
    for (const auto& field : head.fields_) {
        for (const char byte : field.name_) {
            EXPECT_TRUE(byte < 'A' || byte > 'Z');
        }
    }
    EXPECT_EQ(client.data(0), std::string("hello world"));
    EXPECT_TRUE(client.ended(0));
}

TEST(Ruvia, http3_response_field_count_includes_generated_regular_fields) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log request;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));

    std::array<ruvia::http_header_view, ruvia::max_http_header_fields + 1> hints;
    hints.fill({"link", "</style.css>; rel=preload; as=style"});
    const auto all_hints = std::span<const ruvia::http_header_view>(hints);
    EXPECT_EQ(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints, all_hints)), ruvia::http_submit_status::invalid_message);
    ASSERT_EQ(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints, all_hints.first(ruvia::max_http_header_fields))), ruvia::http_submit_status::accepted);

    ruvia::http_response response;
    response.body("hello");
    for (std::size_t i = 0; i < ruvia::max_http_header_fields - 2; ++i) {
        response.header("X-Extra", "value", ruvia::http_response_header_mode::append);
    }
    response.header("X-Overflow", "one extra regular field");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    ASSERT_TRUE(rejected_with(peers.server_.submit_response_head(0, response, plan, std::time_t{1'700'000'000}), ruvia::http_response_head_error::invalid_message));
    response.remove_header("X-Overflow");
    ASSERT_TRUE(peers.server_.submit_response_head(0, response, plan, std::time_t{1'700'000'000}).has_value());
    ASSERT_EQ(peers.server_.submit_data(0, response.body()).status_, ruvia::http_data_submit_status::complete);
    ASSERT_EQ(peers.server_.finish_stream(0), ruvia::http_finish_status::accepted);

    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.headers_.size(), 2U);
    ASSERT_TRUE(client.headers_[0].status_.has_value());
    EXPECT_EQ(client.headers_[0].status_->status(), ruvia::http_status::early_hints);
    EXPECT_EQ(client.headers_[0].fields_.size(), ruvia::max_http_header_fields);
    EXPECT_EQ(client.headers_[1].fields_.size(), ruvia::max_http_header_fields);
    EXPECT_EQ(client.headers_[1].field("content-length"), "5");
    EXPECT_EQ(client.data(0), "hello");
    EXPECT_TRUE(client.ended(0));
}

TEST(Ruvia, http3_field_sections_keep_interleaved_names_and_values_after_submission) {
    for (const std::size_t extra_fields : {std::size_t{0}, std::size_t{34}}) {
        SCOPED_TRACE(extra_fields);
        http3_peers peers;
        EXPECT_TRUE(peers.bind());
        http3_event_log request;
        EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));

        std::vector<std::string> names{std::string(80, 'a'), "X-Small", std::string(64, 'b'), std::string(31, 'c') + "Z" + std::string(31, 'c'), "Z" + std::string(63, 'd'), std::string(64, 'e') + "Z"};
        std::vector<std::string> normalized{std::string(80, 'a'), "x-small", std::string(64, 'b'), std::string(31, 'c') + "z" + std::string(31, 'c'), "z" + std::string(63, 'd'), std::string(64, 'e') + "z"};
        std::vector<std::string> values{"value-0", "value-1", "value-2", "value-3", "value-4", "value-5"};
        for (std::size_t index = 0; index < extra_fields; ++index) {
            names.push_back(std::string("X-Extra-") + std::to_string(index).c_str());
            normalized.push_back(std::string("x-extra-") + std::to_string(index).c_str());
            values.push_back(std::string("value-extra-") + std::to_string(index).c_str());
        }
        const auto expected_values = values;
        std::vector<ruvia::http_header_view> fields;
        for (std::size_t index = 0; index < names.size(); ++index) {
            fields.emplace_back(names[index], values[index]);
        }
        {
            const ruvia::http_interim_response_head hints(ruvia::http_status::early_hints, std::span<const ruvia::http_header_view>(fields));
            EXPECT_TRUE(peers.server_.submit_interim_response_head(0, hints) == ruvia::http_submit_status::accepted);
            ruvia::http_response response;
            for (const auto& field : fields) {
                response.header(field.name(), field.value());
            }
            response.header("Content-Type", "text/plain");
            response.header("Content-Length", "7");
            const auto submitted = peers.server_.submit_streaming_response_head(0, std::move(response), ruvia::http_response_trailer_intent::present, std::time_t{1'700'000'000});
            EXPECT_TRUE(submitted.has_value());
            const auto data = peers.server_.submit_data(0, "payload");
            EXPECT_TRUE(data.status_ == ruvia::http_data_submit_status::complete && data.consumed_bytes_ == 7);
            EXPECT_TRUE(peers.server_.finish_response(0, ruvia::validate_http_response_trailers(std::span<const ruvia::http_header_view>(fields))) == ruvia::http_finish_status::accepted);
        }
        // QPACK encoding happens after every source has been replaced.
        for (auto& name : names) {
            name.assign(name.size(), 'q');
        }
        for (auto& value : values) {
            value.assign(value.size(), 'r');
        }
        http3_event_log client;
        EXPECT_TRUE(peers.to_client(client));
        EXPECT_EQ(client.sequence_, std::string("HHDE"));
        EXPECT_EQ(client.data(0), std::string("payload"));
        const auto* end = client.end(0);
        ASSERT_NE(end, nullptr);
        EXPECT_EQ(client.headers_.size(), std::size_t{2});
        if (client.headers_.size() != 2) {
            return;
        }
        EXPECT_TRUE(client.headers_[0].status_ && client.headers_[0].status_->value() == 103);
        EXPECT_TRUE(client.headers_[1].status_ && client.headers_[1].status_->value() == 200);
        EXPECT_EQ(client.headers_[1].field("content-type"), "text/plain");
        EXPECT_EQ(client.headers_[1].field("content-length"), "7");
        EXPECT_EQ(client.headers_[1].field("date"), "Tue, 14 Nov 2023 22:13:20 GMT");
        for (std::size_t index = 0; index < normalized.size(); ++index) {
            for (const auto& section : client.headers_) {
                EXPECT_TRUE(section.field(normalized[index]) == expected_values[index]);
            }
            EXPECT_TRUE(end->field(normalized[index]) == expected_values[index]);
        }
    }
}

// RFC 9110 §9.3.2: a HEAD response is the head alone, ending the stream.
TEST(Ruvia, http3_buffered_response_head_to_head_request_ends_with_head) {
    http3_peers peers;
    EXPECT_TRUE(peers.bind());
    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, head_request_head, true, request));

    ruvia::http_response response;
    response.body("hello world");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::head, response);
    EXPECT_TRUE(!plan.send_body());
    EXPECT_TRUE(peers.server_.submit_response_head(0, response, plan).has_value());
    // The head ended the stream: content after it is a caller ordering error.
    EXPECT_TRUE(throws_as<std::logic_error>([&] {
        (void)peers.server_.submit_data(0, "x");
    }));
    EXPECT_TRUE(throws_as<std::logic_error>([&] {
        (void)peers.server_.finish_stream(0);
    }));

    http3_event_log client;
    ASSERT_TRUE(peers.to_client([&](const ruvia::http3_event& event) {
        client(event);
        if (const auto* end = event.message_end()) {
            EXPECT_EQ(end->content_semantics(), ruvia::http_message_content_semantics::metadata_only);
            EXPECT_TRUE(end->trailers().empty());
        }
    }));
    EXPECT_EQ(client.sequence_, std::string("HE"));
    EXPECT_TRUE(client.headers_.size() == 1 && client.headers_[0].stream_ended_ && client.headers_[0].status_ && client.headers_[0].status_->value() == 200);
    ASSERT_EQ(client.content_lengths_.size(), std::size_t{1});
    EXPECT_EQ(client.content_lengths_.front().second, 11);
    EXPECT_TRUE(client.data(0).empty());
    EXPECT_TRUE(client.ended(0));
}

// RFC 9110 §8.6: a 304 can report the corresponding 200's length, but a 204
// cannot report any length. Neither response has DATA (RFC 9114 §4.1).
TEST(Ruvia, http3_bodyless_responses_end_while_another_response_is_open) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    constexpr std::string_view etag = "\"original\"";
    const std::array validators{ruvia::http_header_view{"if-none-match", etag}};
    auto conditional = get_request_head;
    conditional.headers_ = validators;

    http3_event_log request;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
    ASSERT_TRUE(peers.send_request(4, conditional, true, request));
    ASSERT_TRUE(peers.send_request(8, {.method_ = "DELETE", .authority_ = "example.test", .target_ = "/expired"}, true, request));

    ruvia::http_response original;
    original.header("etag", etag);
    original.body("original");
    const auto original_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, original);
    ASSERT_TRUE(peers.server_.submit_response_head(0, original, original_plan).has_value());
    ASSERT_EQ(peers.server_.submit_data(0, "ori").consumed_bytes_, 3u);
    http3_event_log full;
    ASSERT_TRUE(peers.to_client(full));
    EXPECT_EQ(full.data(0), "ori");
    EXPECT_FALSE(full.ended(0));

    ruvia::http_response not_modified;
    not_modified.status(ruvia::http_status::not_modified);
    not_modified.header("etag", etag);
    not_modified.header("content-length", "8");
    const auto not_modified_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, not_modified);
    ASSERT_TRUE(peers.server_.submit_response_head(4, not_modified, not_modified_plan).has_value());
    ruvia::http_response deleted;
    deleted.status(ruvia::http_status::no_content);
    const auto deleted_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::delete_, deleted);
    ASSERT_TRUE(peers.server_.submit_response_head(8, deleted, deleted_plan).has_value());

    http3_event_log bodyless;
    ASSERT_TRUE(peers.to_client([&](const ruvia::http3_event& event) {
        bodyless(event);
        if (const auto* head = event.response_head()) {
            const bool is_not_modified = head->stream_id() == 4;
            EXPECT_TRUE(is_not_modified || head->stream_id() == 8);
            EXPECT_EQ(head->head().received_status().value(), is_not_modified ? 304 : 204);
            EXPECT_EQ(head->head().content_length(), is_not_modified ? std::optional<std::uint64_t>{8} : std::nullopt);
            EXPECT_TRUE(head->stream_ended());
        } else if (const auto* end = event.message_end()) {
            EXPECT_EQ(end->content_semantics(), ruvia::http_message_content_semantics::metadata_only);
            EXPECT_TRUE(end->trailers().empty());
        }
    }));
    ASSERT_EQ(bodyless.headers_.size(), 2u);
    const auto cached = std::ranges::find(bodyless.headers_, 4, &http3_headers_record::stream_id_);
    ASSERT_NE(cached, bodyless.headers_.end());
    EXPECT_EQ(cached->field("etag"), etag);
    EXPECT_EQ(cached->field("content-length"), "8");
    const auto empty = std::ranges::find(bodyless.headers_, 8, &http3_headers_record::stream_id_);
    ASSERT_NE(empty, bodyless.headers_.end());
    EXPECT_FALSE(empty->field("content-length").has_value());
    EXPECT_TRUE(bodyless.body_.empty());
    EXPECT_EQ(bodyless.ends_.size(), 2u);
    EXPECT_TRUE(bodyless.ended(4));
    EXPECT_TRUE(bodyless.ended(8));
    EXPECT_TRUE(bodyless.transport_actions_.empty());

    ASSERT_EQ(peers.server_.submit_data(0, "ginal").consumed_bytes_, 5u);
    ASSERT_EQ(peers.server_.finish_stream(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(full));
    EXPECT_EQ(full.data(0), "original");
    EXPECT_TRUE(full.ended(0));
}

// RFC 9114 §4.2: connection-specific fields have no HTTP/3 meaning.
TEST(Ruvia, http3_response_head_rejects_connection_specific_fields) {
    http3_peers peers;
    EXPECT_TRUE(peers.bind());
    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));

    ruvia::http_response response;
    response.header("Connection", "close");
    response.body("bye");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    EXPECT_TRUE(rejected_with(peers.server_.submit_response_head(0, response, plan), ruvia::http_response_head_error::invalid_message));

    ruvia::http_response streamed;
    streamed.header("Keep-Alive", "timeout=5");
    EXPECT_TRUE(rejected_with(peers.server_.submit_streaming_response_head(0, std::move(streamed), ruvia::http_response_trailer_intent::none), ruvia::http_response_head_error::invalid_message));

    // A rejected head sends nothing and leaves the stream able to answer.
    http3_event_log client;
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.headers_.empty());
    response.remove_header("Connection");
    const auto valid_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    EXPECT_TRUE(peers.server_.submit_response_head(0, response, valid_plan).has_value());
    EXPECT_TRUE(peers.server_.submit_data(0, "bye").consumed_bytes_ == 3);
    EXPECT_TRUE(peers.server_.finish_stream(0) == ruvia::http_finish_status::accepted);
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.headers_.size() == 1 && !client.headers_[0].field("connection").has_value());
    EXPECT_EQ(client.data(0), std::string("bye"));
    EXPECT_TRUE(client.ended(0));
}

// The planned Content-Length binds the DATA total exactly: excess is refused
// before anything is copied and an early end leaves the stream open, both as
// invalid_message values a forwarding caller can answer.
TEST(Ruvia, http3_response_content_length_mismatch_is_invalid_message) {
    http3_peers peers;
    EXPECT_TRUE(peers.bind());
    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));
    EXPECT_TRUE(peers.send_request(4, get_request_head, true, request));

    ruvia::http_response response;
    response.body("hello");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    EXPECT_TRUE(peers.server_.submit_response_head(0, response, plan).has_value());
    EXPECT_TRUE(peers.server_.submit_response_head(4, response, plan).has_value());

    EXPECT_TRUE(peers.server_.submit_data(0, "hello!").status_ == ruvia::http_data_submit_status::invalid_message);
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{0});
    EXPECT_TRUE(peers.server_.submit_data(0, "hello").consumed_bytes_ == 5);
    EXPECT_TRUE(peers.server_.submit_data(0, "!").status_ == ruvia::http_data_submit_status::invalid_message);
    EXPECT_TRUE(peers.server_.finish_stream(0) == ruvia::http_finish_status::accepted);

    EXPECT_TRUE(peers.server_.submit_data(4, "hel").consumed_bytes_ == 3);
    EXPECT_TRUE(peers.server_.finish_stream(4) == ruvia::http_finish_status::invalid_message);
    EXPECT_TRUE(peers.server_.submit_data(4, "lo").consumed_bytes_ == 2);
    EXPECT_TRUE(peers.server_.finish_stream(4) == ruvia::http_finish_status::accepted);

    http3_event_log client;
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.data(0), std::string("hello"));
    EXPECT_EQ(client.data(4), std::string("hello"));
    EXPECT_TRUE(client.ended(0) && client.ended(4));
    EXPECT_TRUE(!peers.client_.connection_error().has_value());
}

// RFC 9114 §4.1: a streaming response carries its trailer section in a
// HEADERS frame after the DATA frames.
TEST(Ruvia, http3_streaming_response_head_sends_trailers_after_data) {
    http3_peers peers;
    EXPECT_TRUE(peers.bind());
    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));

    ruvia::http_response head;
    head.header("Content-Type", "text/plain");
    const auto submitted = peers.server_.submit_streaming_response_head(0, std::move(head), ruvia::http_response_trailer_intent::present);
    EXPECT_TRUE(submitted.has_value());
    if (!submitted) {
        return;
    }
    EXPECT_TRUE(std::holds_alternative<ruvia::http_multiplexed_frames>(submitted->framing()));
    EXPECT_TRUE(submitted->trailers_available());
    EXPECT_TRUE(submitted->head_disposition() == ruvia::http_response_stream_head_disposition::body_open);

    EXPECT_TRUE(peers.server_.submit_data(0, "chunk-1;").consumed_bytes_ == 8);
    EXPECT_TRUE(peers.server_.submit_data(0, "chunk-2").consumed_bytes_ == 7);
    const std::array trailer_fields{ruvia::http_header_view{"X-Checksum", "c2f1"}};
    EXPECT_TRUE(peers.server_.finish_response(0, ruvia::validate_http_response_trailers(std::span<const ruvia::http_header_view>(trailer_fields))) == ruvia::http_finish_status::accepted);
    // The trailer section was the last thing the stream may carry.
    EXPECT_TRUE(throws_as<std::logic_error>([&] {
        (void)peers.server_.submit_data(0, "late");
    }));

    http3_event_log client;
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.sequence_, std::string("HDE"));
    EXPECT_EQ(client.headers_.size(), std::size_t{1});
    if (client.headers_.size() != 1) {
        return;
    }
    EXPECT_TRUE(client.headers_[0].status_ && client.headers_[0].status_->value() == 200);
    EXPECT_TRUE(client.headers_[0].field("content-type") == std::string_view("text/plain"));
    EXPECT_TRUE(!client.headers_[0].field("content-length").has_value());
    EXPECT_TRUE(!client.headers_[0].stream_ended_);
    EXPECT_EQ(client.data(0), std::string("chunk-1;chunk-2"));
    // The trailer section arrives with the message end.
    const auto* end = client.end(0);
    ASSERT_NE(end, nullptr);
    EXPECT_EQ(end->trailers_.size(), std::size_t{1});
    EXPECT_TRUE(end->field("x-checksum") == std::string_view("c2f1"));
}

// RFC 9114 §4.1 and RFC 9530 §2: a Content-Digest trailer covers the DATA
// on its response stream, even when a separate response finishes in between.
TEST(Ruvia, http3_content_digest_trailer_stays_with_interleaved_streaming_response) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    constexpr ruvia::http_stream_id digest_stream = 0;
    constexpr ruvia::http_stream_id other_stream = 4;
    constexpr std::array te{ruvia::http_header_view{"TE", "trailers"}};
    auto request = get_request_head;
    request.headers_ = te;
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(digest_stream, request, true, server));
    ASSERT_TRUE(peers.send_request(other_stream, get_request_head, true, server));

    ruvia::http_response streaming;
    streaming.header("Content-Length", "6");
    streaming.header("Trailer", "Content-Digest");
    ASSERT_TRUE(peers.server_.submit_streaming_response_head(digest_stream, std::move(streaming), ruvia::http_response_trailer_intent::present).has_value());
    ASSERT_EQ(peers.server_.submit_data(digest_stream, "abc").consumed_bytes_, std::size_t{3});
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "HD");
    EXPECT_EQ(client.headers_.front().stream_id_, digest_stream);
    EXPECT_EQ(client.headers_.front().field("content-length"), "6");
    EXPECT_EQ(client.headers_.front().field("trailer"), "Content-Digest");
    EXPECT_FALSE(client.headers_.front().field("content-digest").has_value());
    EXPECT_EQ(client.data(digest_stream), "abc");

    ruvia::http_response other;
    other.body("side");
    const auto other_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, other);
    ASSERT_TRUE(peers.server_.submit_response_head(other_stream, other, other_plan).has_value());
    ASSERT_EQ(peers.server_.submit_data(other_stream, other.body()).consumed_bytes_, std::size_t{4});
    ASSERT_EQ(peers.server_.finish_stream(other_stream), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "HDHDE");
    EXPECT_EQ(client.headers_.back().stream_id_, other_stream);
    EXPECT_EQ(client.data(other_stream), "side");
    ASSERT_NE(client.end(other_stream), nullptr);
    EXPECT_TRUE(client.end(other_stream)->trailers_.empty());
    EXPECT_FALSE(client.ended(digest_stream));

    // SHA-256 of "abcdef"; queue the trailer before the final DATA is relayed.
    constexpr std::string_view digest = "sha-256=:vvV+x/U6bUC+tkCngKY5yDvCmsipgW8fxsXG3Nk8RyE=:";
    constexpr std::array fields{ruvia::http_header_view{"Content-Digest", digest}};
    ASSERT_EQ(peers.server_.submit_data(digest_stream, "def").consumed_bytes_, std::size_t{3});
    ASSERT_EQ(peers.server_.finish_response(digest_stream, ruvia::validate_http_response_trailers(fields)), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "HDHDEDE");
    EXPECT_EQ(client.data(digest_stream), "abcdef");
    ASSERT_NE(client.end(digest_stream), nullptr);
    EXPECT_EQ(client.end(digest_stream)->field("content-digest"), digest);
    EXPECT_TRUE(client.transport_actions_.empty());
    EXPECT_FALSE(peers.client_.connection_error().has_value());
}

// RFC 9114 §4.1: interim responses precede the final head on the same stream.
TEST(Ruvia, http3_interim_response_precedes_final_head) {
    http3_peers peers;
    EXPECT_TRUE(peers.bind());
    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));

    const std::array links{ruvia::http_header_view{"Link", "</style.css>; rel=preload; as=style"}};
    const ruvia::http_interim_response_head early_hints(ruvia::http_status::early_hints, std::span<const ruvia::http_header_view>(links));
    EXPECT_TRUE(peers.server_.submit_interim_response_head(0, early_hints) == ruvia::http_submit_status::accepted);

    ruvia::http_response response;
    response.body("page");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    EXPECT_TRUE(peers.server_.submit_response_head(0, response, plan).has_value());
    // Once the final head is committed no interim response may follow.
    EXPECT_TRUE(peers.server_.submit_interim_response_head(0, early_hints) == ruvia::http_submit_status::invalid_state);
    EXPECT_TRUE(peers.server_.submit_data(0, "page").consumed_bytes_ == 4);
    EXPECT_TRUE(peers.server_.finish_stream(0) == ruvia::http_finish_status::accepted);

    http3_event_log client;
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.sequence_, std::string("HHDE"));
    EXPECT_EQ(client.headers_.size(), std::size_t{2});
    if (client.headers_.size() != 2) {
        return;
    }
    EXPECT_TRUE(client.headers_[0].status_ && client.headers_[0].status_->value() == 103);
    EXPECT_TRUE(client.headers_[0].field("link") == std::string_view("</style.css>; rel=preload; as=style"));
    EXPECT_TRUE(!client.headers_[0].stream_ended_);
    EXPECT_TRUE(client.headers_[1].status_ && client.headers_[1].status_->value() == 200);
    EXPECT_TRUE(client.headers_[1].field("content-length") == std::string_view("4"));
    EXPECT_EQ(client.data(0), std::string("page"));
}

TEST(Ruvia, http3_interim_response_is_closed_after_peer_stops_response) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log request;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
    ASSERT_EQ(peers.client_.shutdown_stream_read(0), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.shutdown_stream_write(0, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
    const auto peer_stop = peers.server_.next_event();
    ASSERT_TRUE(peer_stop);
    ASSERT_NE(peer_stop->transport_action(), nullptr);
    EXPECT_EQ(peer_stop->transport_action()->action(), ruvia::http3_transport_action::stop_sending);
    EXPECT_EQ(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints)), ruvia::http_submit_status::closed);

    ASSERT_TRUE(peers.send_request(4, get_request_head, true, request));
    ASSERT_TRUE(submit_no_content_response(peers.server_, 4).has_value());
    http3_event_log response;
    ASSERT_TRUE(peers.to_client(response));
    EXPECT_EQ(response.sequence_, "HE");
    ASSERT_EQ(response.headers_.size(), 1u);
    EXPECT_EQ(response.headers_.front().stream_id_, 4u);
    EXPECT_NE(response.end(4), nullptr);
}

TEST(Ruvia, http3_early_complete_response_survives_stop_sending_for_request) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log request;
    ASSERT_TRUE(peers.send_request(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming(6)}, false, request));
    ASSERT_EQ(peers.client_.submit_data(0, "abc").consumed_bytes_, 3u);
    std::vector<http3_withheld_acknowledgement> withheld;
    ASSERT_TRUE(relay_http3(peers.client_, peers.server_, request, peers.timestamp_, &withheld));
    EXPECT_EQ(request.sequence_, "HD");
    EXPECT_EQ(request.data(0), "abc");
    ASSERT_EQ(peers.client_.submit_data(0, "def").consumed_bytes_, 3U);
    ASSERT_EQ(peers.server_.shutdown_stream_read(0), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.client_.shutdown_stream_write(0, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::accepted);
    EXPECT_EQ(peers.client_.unacknowledged_data_bytes(0), 3U);
    ASSERT_TRUE(acknowledge_http3(peers.client_, withheld));
    EXPECT_EQ(peers.client_.unacknowledged_data_bytes(0), 0U);

    http3_event_log response;
    while (auto event = peers.client_.next_event()) {
        response(*event);
    }
    EXPECT_EQ(response.sequence_, "T");
    ruvia::http_response head;
    head.status(ruvia::http_status::no_content);
    ASSERT_TRUE(peers.server_.submit_response_head(0, head, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::post, head)).has_value());
    ASSERT_TRUE(peers.to_client(response));
    EXPECT_EQ(response.sequence_, "THE");
    ASSERT_EQ(response.headers_.size(), 1u);
    EXPECT_TRUE(response.headers_.front().status_ && response.headers_.front().status_->value() == 204);
    EXPECT_TRUE(response.headers_.front().stream_ended_);
    EXPECT_NE(response.end(0), nullptr);
}

// submit_data() holds at most max_stream_output_bytes_ unacknowledged DATA per
// stream; acknowledgements free the budget and delivery stays in order.
TEST(Ruvia, http3_submit_data_is_bounded_by_unacknowledged_output) {
    http3_peers peers({.max_stream_output_bytes_ = 8});
    EXPECT_TRUE(peers.bind());
    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));

    ruvia::http_response head;
    EXPECT_TRUE(peers.server_.submit_streaming_response_head(0, std::move(head), ruvia::http_response_trailer_intent::none).has_value());

    constexpr std::string_view payload = "abcdefghijklmnopqrst";
    const auto first = peers.server_.submit_data(0, payload);
    EXPECT_TRUE(first.status_ == ruvia::http_data_submit_status::backpressured);
    EXPECT_EQ(first.consumed_bytes_, std::size_t{8});
    const auto blocked = peers.server_.submit_data(0, payload.substr(8));
    EXPECT_TRUE(blocked.status_ == ruvia::http_data_submit_status::backpressured);
    EXPECT_EQ(blocked.consumed_bytes_, std::size_t{0});
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{8});

    // Delivery alone frees nothing: the budget waits for the acknowledgement.
    http3_event_log client;
    std::vector<http3_withheld_acknowledgement> withheld;
    EXPECT_TRUE(peers.to_client(client, &withheld));
    EXPECT_EQ(client.data(0), std::string(payload.substr(0, 8)));
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{8});
    EXPECT_TRUE(peers.server_.submit_data(0, payload.substr(8)).status_ == ruvia::http_data_submit_status::backpressured);

    EXPECT_TRUE(acknowledge_http3(peers.server_, withheld));
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{0});
    const auto second = peers.server_.submit_data(0, payload.substr(8));
    EXPECT_TRUE(second.status_ == ruvia::http_data_submit_status::backpressured);
    EXPECT_EQ(second.consumed_bytes_, std::size_t{8});
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{8});

    EXPECT_TRUE(peers.to_client(client));
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{0});
    const auto third = peers.server_.submit_data(0, payload.substr(16));
    EXPECT_TRUE(third.status_ == ruvia::http_data_submit_status::complete);
    EXPECT_EQ(third.consumed_bytes_, std::size_t{4});
    EXPECT_TRUE(peers.server_.finish_stream(0) == ruvia::http_finish_status::accepted);
    EXPECT_TRUE(peers.to_client(client));

    EXPECT_EQ(client.data(0), std::string(payload));
    EXPECT_TRUE(client.ended(0));
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{0});
}

TEST(Ruvia, http3_appending_during_an_output_offer_preserves_the_borrow_and_fin) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));

    auto& client = peers.client_;
    const std::string prefix(80, 'a');
    ASSERT_EQ(client.submit_data(0, "abc").consumed_bytes_, 3U);
    ASSERT_EQ(client.submit_data(0, prefix).consumed_bytes_, prefix.size());
    ruvia::http3_stream_output offer;
    ASSERT_EQ(client.peek_output(1024, offer).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(offer.stream_id_, 0U);
    ASSERT_FALSE(offer.fin_);

    // QUIC has not committed this offer. Subsequent writes must not extend
    // it in place or invalidate its buffers, including on a storage spill.
    const std::string middle(256, 'b');
    ASSERT_EQ(client.submit_data(0, middle).consumed_bytes_, middle.size());
    ASSERT_EQ(client.submit_data(0, std::string("c\0d", 3)).consumed_bytes_, 3U);
    const std::string tail(4096, 'e');
    constexpr std::size_t write_size = 16;
    for (std::size_t offset = 0; offset < tail.size(); offset += write_size) {
        const auto end = offset + write_size == tail.size() ? ruvia::http_stream_end::end_stream : ruvia::http_stream_end::keep_open;
        ASSERT_EQ(client.submit_data(0, std::string_view(tail).substr(offset, write_size), end).consumed_bytes_, write_size);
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

TEST(Ruvia, http3_partial_body_ack_preserves_later_chunks_and_reset_discards_only_unsent_data) {
    http3_peers peers({}, {.max_stream_output_bytes_ = 8});
    ASSERT_TRUE(peers.bind());
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));

    std::string prefix("a\0b", 3);
    ASSERT_EQ(peers.client_.submit_data(0, prefix).consumed_bytes_, 3U);
    prefix.assign("xxx");
    ASSERT_EQ(peers.client_.submit_data(0, ruvia::outbound_bytes("cd")).consumed_bytes_, 2U);
    const auto suffix = http3_bytes("efg");
    ASSERT_EQ(peers.client_.submit_data(0, std::vector<std::byte>(suffix.begin(), suffix.end())).consumed_bytes_, 3U);
    std::vector<http3_withheld_acknowledgement> withheld;
    ASSERT_TRUE(relay_http3(peers.client_, peers.server_, server, peers.timestamp_, &withheld));
    ASSERT_EQ(server.data(0), std::string("a\0bcdefg", 8));

    std::size_t wire_bytes = 0;
    for (const auto& ack : withheld) {
        ASSERT_EQ(ack.stream_id_, 0U);
        wire_bytes += ack.bytes_;
    }
    // Leave two bytes of the vector in flight while queuing more data.
    ASSERT_GE(wire_bytes, 8U);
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

TEST(Ruvia, http3_rolling_acks_keep_later_data_pinned_across_a_write_reset) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
    auto& client = peers.client_;

    // Keep one delivery in flight. Grow the backlog after the ACK window
    // has slid, then cancel a second burst before the reader sees it.
    std::vector<http3_withheld_acknowledgement> in_flight;
    std::string expected;
    constexpr unsigned burst = 64;
    for (unsigned round = 0; round <= burst; ++round) {
        const auto count = round == burst ? burst : 1U;
        for (unsigned i = 0; i < count; ++i) {
            const auto value = static_cast<unsigned char>(expected.size());
            expected.push_back(static_cast<char>(value));
            ASSERT_EQ(client.submit_data(0, std::vector<std::byte>{std::byte{value}}).consumed_bytes_, 1U);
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

TEST(Ruvia, http3_transport_backpressure_preserves_data_trailers_and_fin) {
    http3_peers peers({.max_stream_output_bytes_ = 4}, {.qpack_max_dtable_capacity_ = 0});
    ASSERT_TRUE(peers.bind());
    constexpr std::array te{ruvia::http_header_view{"TE", "trailers"}};
    auto request = get_request_head;
    request.headers_ = te;
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, request, true, server));
    ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));

    ruvia::http_response response;
    response.header("Content-Length", "8");
    response.header("Trailer", "ETag");
    ASSERT_TRUE(peers.server_.submit_streaming_response_head(0, std::move(response), ruvia::http_response_trailer_intent::present).has_value());
    const auto first = peers.server_.submit_data(0, "abcdefgh");
    ASSERT_EQ(first.status_, ruvia::http_data_submit_status::backpressured);
    ASSERT_EQ(first.consumed_bytes_, std::size_t{4});
    http3_event_log client;
    std::vector<http3_withheld_acknowledgement> withheld;
    ASSERT_TRUE(peers.to_client(client, &withheld));
    EXPECT_EQ(client.data(0), "abcd");
    EXPECT_EQ(peers.server_.submit_data(0, "efgh").consumed_bytes_, std::size_t{0});
    ASSERT_TRUE(acknowledge_http3(peers.server_, withheld));
    withheld.clear();

    ASSERT_EQ(peers.server_.block_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.submit_data(0, "efgh").consumed_bytes_, std::size_t{4});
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
    EXPECT_TRUE(client.ended(4));
    ASSERT_FALSE(client.ended(0));

    // The transport accepts only a prefix of the trailing HEADERS offer.
    ASSERT_EQ(peers.server_.unblock_stream(0), ruvia::http3_transport_status::accepted);
    ruvia::http3_stream_output output;
    ASSERT_EQ(peers.server_.peek_output(64 * 1024, output).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(output.stream_id_, 0);
    ASSERT_GT(output.byte_size(), std::size_t{1});
    const auto first_trailer_byte = output.buffers_.front().first(1);
    ASSERT_EQ(peers.server_.commit_output(0, first_trailer_byte.size()), ruvia::http3_transport_status::accepted);
    withheld.push_back({0, first_trailer_byte.size()});
    ASSERT_EQ(peers.client_.read_stream(0, first_trailer_byte, ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(peers.client_.next_event().has_value());
    ASSERT_EQ(peers.server_.block_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_client(client, &withheld));
    ASSERT_FALSE(client.ended(0));
    ASSERT_EQ(peers.server_.unblock_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_client(client, &withheld));
    ASSERT_NE(client.end(0), nullptr);
    EXPECT_EQ(client.end(0)->field("etag"), "\"result\"");
    EXPECT_EQ(client.data(0), "abcdefgh");
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{4});
    ASSERT_TRUE(acknowledge_http3(peers.server_, withheld));
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{0});
}

TEST(Ruvia, http3_connect_response_has_no_content_framing_and_preserves_half_close) {
    http3_peers peers;
    EXPECT_TRUE(peers.bind());
    ASSERT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "echo.test:443"}) == ruvia::http_submit_status::accepted);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    ruvia::http_response response;
    response.status(ruvia::http_status::ok);
    response.header("content-length", "0");
    EXPECT_TRUE(peers.server_.submit_connect_response_head(0, response) == ruvia::http_submit_status::invalid_message);
    ruvia::http_response accepted;
    accepted.status(ruvia::http_status::ok);
    EXPECT_TRUE(peers.server_.submit_connect_response_head(0, accepted) == ruvia::http_submit_status::accepted);
    http3_event_log client;
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.headers_.size() == 1 && !client.headers_[0].stream_ended_ && !client.headers_[0].field("content-length") && !client.headers_[0].field("transfer-encoding"));
    constexpr std::array trailers{ruvia::http_header_view{"ETag", "\"tunnel\""}};
    const auto response_trailers = ruvia::validate_http_response_trailers(trailers);
    EXPECT_EQ(peers.client_.finish_request(0, trailers), ruvia::http_finish_status::invalid_message);
    EXPECT_EQ(peers.server_.finish_response(0, response_trailers), ruvia::http_finish_status::invalid_message);
    EXPECT_TRUE(peers.client_.submit_data(0, "request").consumed_bytes_ == 7);
    EXPECT_TRUE(peers.client_.finish_stream(0) == ruvia::http_finish_status::accepted);
    EXPECT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.data(0) == "request" && server.tunnel_ended(0));
    EXPECT_TRUE(peers.server_.submit_data(0, "reply").consumed_bytes_ == 5);
    EXPECT_TRUE(peers.server_.finish_stream(0) == ruvia::http_finish_status::accepted);
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.data(0) == "reply" && client.tunnel_ended(0));
}

TEST(Ruvia, http3_websocket_extended_connect_commits_negotiated_200) {
    http3_peers peers({.enable_connect_protocol_ = true});
    EXPECT_TRUE(peers.bind());
    http3_event_log client;
    EXPECT_TRUE(peers.to_client(client));
    constexpr std::array fields{ruvia::http_header_view{"sec-websocket-version", "13"}};
    ASSERT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "CONNECT", .protocol_ = "websocket", .authority_ = "example.test", .target_ = "/ws", .headers_ = fields}) == ruvia::http_submit_status::accepted);
    std::optional<ruvia::http_stream_request_head_event> head;
    EXPECT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
        if (auto* received = event.request_head()) {
            head.emplace(std::move(*received));
        }
    }));
    EXPECT_TRUE(head.has_value());
    if (!head) {
        return;
    }
    const auto request = head->build_request();
    const auto validation = peers.server_.validate_websocket_handshake(0, request);
    EXPECT_TRUE(validation.has_value());
    // RFC 9114 §4.2.2 charges names and values plus 32 bytes per field,
    // including :status, not the HTTP/1 status line and upgrade fields.
    constexpr std::string_view name = "x-budget";
    constexpr auto exact_size = ruvia::max_http_header_bytes - name.size() - std::string_view(":status").size() - std::string_view("200").size() - 2U * 32U;
    const std::string value(exact_size + 1, 'a');
    const std::array over_budget{ruvia::http_header_view{name, value}};
    const auto rejected = peers.server_.submit_websocket_handshake(0, request, validation, {.response_headers_ = over_budget});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error(), ruvia::http_response_head_error::invalid_message);
    const std::string_view exact(value.data(), exact_size);
    const std::array fits{ruvia::http_header_view{name, exact}};
    ASSERT_TRUE(peers.server_.submit_websocket_handshake(0, request, validation, {.response_headers_ = fits}).has_value());
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.headers_.size(), 1U);
    const auto& response = client.headers_.front();
    ASSERT_TRUE(response.status_.has_value());
    EXPECT_EQ(response.status_->value(), 200);
    EXPECT_FALSE(response.field("content-length"));
    EXPECT_FALSE(response.field("sec-websocket-accept"));
    EXPECT_EQ(response.field(name), exact);
}

TEST(Ruvia, http3_websocket_bootstrap_requires_a_pending_open_stream) {
    enum class termination : std::uint8_t { fin_with_head,
        fin_after_head,
        receive_reset,
        send_stop,
        send_stop_before_head,
        rejected };
    for (const auto cause : {termination::fin_with_head, termination::fin_after_head, termination::receive_reset, termination::send_stop, termination::send_stop_before_head, termination::rejected}) {
        SCOPED_TRACE(static_cast<unsigned>(cause));
        http3_peers peers({.enable_connect_protocol_ = true});
        ASSERT_TRUE(peers.bind());
        http3_event_log client;
        ASSERT_TRUE(peers.to_client(client));
        const ruvia::websocket_client_negotiation negotiation(ruvia::websocket_client_negotiation_config_view{});
        ASSERT_EQ(peers.client_.submit_websocket_request_head(0, negotiation, "https", "example.test", "/ws"), ruvia::http_submit_status::accepted);
        if (cause == termination::fin_with_head) {
            ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
        } else if (cause == termination::send_stop_before_head) {
            ASSERT_EQ(peers.server_.shutdown_stream_write(0, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::accepted);
            ASSERT_TRUE(peers.server_.next_event().has_value());
        }
        std::optional<ruvia::http_stream_request_head_event> head;
        ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
            if (auto* received = event.request_head()) {
                head.emplace(std::move(*received));
            }
        }));
        ASSERT_TRUE(head.has_value());
        const auto request = head->build_request();
        const auto validation = peers.server_.validate_websocket_handshake(0, request);
        const bool open_before_transition = cause != termination::fin_with_head && cause != termination::send_stop_before_head;
        ASSERT_EQ(validation.has_value(), open_before_transition);
        switch (cause) {
            case termination::fin_with_head:
            case termination::send_stop_before_head:
                break;
            case termination::fin_after_head: {
                ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
                http3_event_log server;
                ASSERT_TRUE(peers.to_server(server));
                break;
            }
            case termination::receive_reset:
                ASSERT_EQ(peers.server_.shutdown_stream_read(0, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::accepted);
                break;
            case termination::send_stop:
                ASSERT_EQ(peers.server_.shutdown_stream_write(0, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::accepted);
                break;
            case termination::rejected: {
                ruvia::http_response response;
                response.status(ruvia::http_status::forbidden);
                const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::connect, response);
                ASSERT_TRUE(peers.server_.submit_response_head(0, response, plan).has_value());
                break;
            }
        }
        const auto revalidated = peers.server_.validate_websocket_handshake(0, request);
        ASSERT_FALSE(revalidated.has_value());
        EXPECT_EQ(revalidated.error(), ruvia::websocket_handshake_error::invalid_request);
        const auto submitted = peers.server_.submit_websocket_handshake(0, request, validation);
        ASSERT_FALSE(submitted.has_value());
        EXPECT_EQ(submitted.error(), cause == termination::send_stop || cause == termination::send_stop_before_head ? ruvia::http_response_head_error::closed : ruvia::http_response_head_error::invalid_state);
    }
}

TEST(Ruvia, http3_client_processes_600_to_999_statuses_as_server_errors) {
    for (const unsigned code : {600U, 999U}) {
        SCOPED_TRACE(code);
        http3_peers peers;
        ASSERT_TRUE(peers.bind());
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        std::string digits(3, '0');
        digits[0] = static_cast<char>('0' + code / 100);
        digits[1] = static_cast<char>('0' + code / 10 % 10);
        digits[2] = static_cast<char>('0' + code % 10);
        std::string wire;
        append_http3_wire_headers(wire, {{":status", digits}, {"content-length", "3"}});
        append_http3_wire_frame(wire, 0, "err");
        http3_event_log client;
        ASSERT_TRUE(receive_http3_wire_response(peers, 0, wire, true, client).status_ == ruvia::http3_transport_status::accepted);
        ASSERT_EQ(client.headers_.size(), std::size_t{1});
        ASSERT_TRUE(client.headers_[0].status_.has_value());
        EXPECT_EQ(client.headers_[0].status_->value(), code);
        EXPECT_TRUE(client.headers_[0].status_->status() == ruvia::http_status::internal_server_error);
        EXPECT_FALSE(client.headers_[0].field(":status").has_value());
        EXPECT_EQ(client.data(0), "err");
        EXPECT_TRUE(client.ended(0));
        EXPECT_TRUE(client.transport_actions_.empty());
        EXPECT_FALSE(peers.client_.connection_error().has_value());
    }
}

// The official nghttp3 dependency rejects 000..099 before the application
// callback. Keep this explicitly accepted dependency exception visible.
TEST(Ruvia, http3_official_nghttp3_rejects_000_to_099_before_publishing_client_heads) {
    for (const std::string_view digits : {"000", "099"}) {
        SCOPED_TRACE(digits);
        http3_peers peers;
        ASSERT_TRUE(peers.bind());
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        std::string wire;
        append_http3_wire_headers(wire, {{":status", digits}});
        http3_event_log client;
        const auto result = receive_http3_wire_response(peers, 0, wire, true, client);
        EXPECT_TRUE(client.headers_.empty());
        EXPECT_FALSE(client.ended(0));
        EXPECT_TRUE(rejected_http3_message(result, peers.client_, client, 0));
    }
}

TEST(Ruvia, http3_client_rejects_invalid_response_heads_before_publication) {
    const std::vector<std::vector<http3_wire_field>> invalid_heads{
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
    for (std::size_t index = 0; index < invalid_heads.size(); ++index) {
        SCOPED_TRACE(index);
        http3_peers peers;
        ASSERT_TRUE(peers.bind());
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        std::string wire;
        append_http3_wire_headers(wire, invalid_heads[index]);
        http3_event_log client;
        const auto result = receive_http3_wire_response(peers, 0, wire, true, client);
        EXPECT_TRUE(client.headers_.empty());
        EXPECT_FALSE(client.ended(0));
        EXPECT_TRUE(rejected_http3_message(result, peers.client_, client, 0));
    }
}

TEST(Ruvia, http3_client_validates_interim_final_and_retained_trailer_fields_on_wire) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    std::string wire;
    append_http3_wire_headers(wire, {{":status", "103"}, {"link", "</style.css>; rel=preload"}});
    append_http3_wire_headers(wire, {{":status", "200"}, {"content-length", "3"}, {"x-head", "valid"}});
    append_http3_wire_frame(wire, 0, "abc");
    append_http3_wire_headers(wire, {{"content-length", "999"}, {"host", "wrong.test"}, {"x-checksum", "sha-256=abc"}, {"server-timing", "db;dur=5"}});
    http3_event_log client;
    ASSERT_TRUE(receive_http3_wire_response(peers, 0, wire, true, client).status_ == ruvia::http3_transport_status::accepted);
    ASSERT_EQ(client.headers_.size(), std::size_t{2});
    ASSERT_TRUE(client.headers_[0].status_.has_value());
    ASSERT_TRUE(client.headers_[1].status_.has_value());
    EXPECT_EQ(client.headers_[0].status_->value(), 103);
    EXPECT_EQ(client.headers_[1].status_->value(), 200);
    EXPECT_TRUE(client.headers_[1].field("x-head") == "valid");
    // RFC 9110 §6.5.1: fields forbidden in trailers are discarded.
    const auto* end = client.end(0);
    ASSERT_NE(end, nullptr);
    EXPECT_EQ(end->trailers_.size(), std::size_t{2});
    EXPECT_FALSE(end->field("content-length").has_value());
    EXPECT_FALSE(end->field("host").has_value());
    EXPECT_TRUE(end->field("x-checksum") == "sha-256=abc");
    EXPECT_TRUE(end->field("server-timing") == "db;dur=5");
    EXPECT_EQ(client.data(0), "abc");
    EXPECT_EQ(client.sequence_, "HHDE");
    EXPECT_TRUE(client.transport_actions_.empty());
}

TEST(Ruvia, http3_response_trailers_are_published_at_separate_fin) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    constexpr std::array te{ruvia::http_header_view{"TE", "trailers"}};
    auto request = get_request_head;
    request.headers_ = te;
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, request, true, server));
    ASSERT_TRUE(peers.send_request(4, request, true, server));

    std::string wire;
    append_http3_wire_headers(wire, {{":status", "200"}, {"content-length", "3"}, {"trailer", "etag"}});
    append_http3_wire_frame(wire, 0, "abc");
    append_http3_wire_headers(wire, {{"etag", "\"abc\""}});
    http3_event_log client;
    ASSERT_EQ(receive_http3_wire_response(peers, 0, wire, false, client).status_, ruvia::http3_transport_status::accepted);
    EXPECT_EQ(client.sequence_, "HD");
    EXPECT_EQ(client.data(0), "abc");
    EXPECT_FALSE(client.ended(0));
    EXPECT_FALSE(peers.client_.header_block_in_progress());

    // Both sections are complete before either FIN. End the streams in
    // reverse order; each must retain its own trailers, not the last decoded.
    wire.clear();
    append_http3_wire_headers(wire, {{":status", "200"}, {"trailer", "etag"}});
    append_http3_wire_headers(wire, {{"etag", "\"other\""}});
    ASSERT_EQ(receive_http3_wire_response(peers, 4, wire, false, client).status_, ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(peers.client_.header_block_in_progress());
    ASSERT_EQ(client.sequence_, "HDH");
    ASSERT_EQ(receive_http3_wire_response(peers, 4, {}, true, client).status_, ruvia::http3_transport_status::accepted);
    ASSERT_NE(client.end(4), nullptr);
    EXPECT_EQ(client.end(4)->field("etag"), "\"other\"");
    EXPECT_FALSE(client.ended(0));
    ASSERT_EQ(receive_http3_wire_response(peers, 0, {}, true, client).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(client.sequence_, "HDHEE");
    ASSERT_NE(client.end(0), nullptr);
    EXPECT_EQ(client.end(0)->field("etag"), "\"abc\"");
}

TEST(Ruvia, http3_client_rejects_invalid_trailer_sections_without_publishing_partial_fields) {
    const std::vector<std::vector<http3_wire_field>> invalid_trailers{
        {{"x-checksum", "valid"}, {":status", "200"}},
        {{"x-checksum", "valid"}, {":path", "/"}},
        {{"x-checksum", "valid"}, {"te", "trailers"}},
    };
    for (std::size_t index = 0; index < invalid_trailers.size(); ++index) {
        SCOPED_TRACE(index);
        http3_peers peers;
        ASSERT_TRUE(peers.bind());
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        std::string wire;
        append_http3_wire_headers(wire, {{":status", "200"}, {"content-length", "3"}});
        append_http3_wire_frame(wire, 0, "abc");
        http3_event_log client;
        ASSERT_TRUE(receive_http3_wire_response(peers, 0, wire, false, client).status_ == ruvia::http3_transport_status::accepted);
        ASSERT_EQ(client.headers_.size(), std::size_t{1});
        wire.clear();
        append_http3_wire_headers(wire, invalid_trailers[index]);
        const auto result = receive_http3_wire_response(peers, 0, wire, true, client);
        EXPECT_EQ(client.headers_.size(), std::size_t{1});
        EXPECT_FALSE(client.ended(0));
        EXPECT_TRUE(rejected_http3_message(result, peers.client_, client, 0));
    }
}

TEST(Ruvia, http3_received_request_trailers_obey_shared_byte_budget) {
    for (const bool over_limit : {false, true}) {
        SCOPED_TRACE(over_limit);
        // The negotiated limit allows more than the shared trailer quota.
        http3_peers peers({.max_field_section_size_ = 2 * ruvia::max_http_header_bytes});
        ASSERT_TRUE(peers.bind());
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()}, false, server));

        constexpr std::string_view first_name = "x-first";
        constexpr std::string_view last_name = "x-final";
        constexpr auto value_bytes = ruvia::max_http_header_bytes - first_name.size() - last_name.size() - 2 * ruvia::http_field_line_overhead - 2;
        const std::string first_value(value_bytes / 2, 'a');
        const std::string last_value(value_bytes - first_value.size() + static_cast<std::size_t>(over_limit), 'b');
        const std::array trailers{http3_wire_field{first_name, first_value}, http3_wire_field{last_name, last_value}};
        std::string wire;
        append_http3_wire_headers(wire, trailers);
        ASSERT_EQ(receive_http3_wire(peers.server_, 0, wire, true, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
        const auto* end = server.end(0);
        if (over_limit) {
            EXPECT_EQ(end, nullptr);
            EXPECT_TRUE(has_local_message_error(server, 0));
        } else {
            ASSERT_NE(end, nullptr);
            ASSERT_EQ(end->trailers_.size(), trailers.size());
            EXPECT_EQ(end->field(first_name), first_value);
            EXPECT_EQ(end->field(last_name), last_value);
        }
        EXPECT_FALSE(peers.server_.connection_error());
    }
}

TEST(Ruvia, http3_client_rejects_short_and_excess_content_without_publishing_completion) {
    for (const std::string_view declared : {"2", "4"}) {
        SCOPED_TRACE(declared);
        http3_peers peers;
        ASSERT_TRUE(peers.bind());
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        std::string wire;
        append_http3_wire_headers(wire, {{":status", "200"}, {"content-length", declared}});
        http3_event_log client;
        ASSERT_TRUE(receive_http3_wire_response(peers, 0, wire, false, client).status_ == ruvia::http3_transport_status::accepted);
        ASSERT_EQ(client.headers_.size(), std::size_t{1});
        wire.clear();
        append_http3_wire_frame(wire, 0, "abc");
        const auto result = receive_http3_wire_response(peers, 0, wire, true, client);
        EXPECT_FALSE(client.ended(0));
        EXPECT_TRUE(rejected_http3_message(result, peers.client_, client, 0));
    }
}

TEST(Ruvia, http3_core_response_validation_resets_only_the_malformed_stream) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));
    std::string wire;
    // nghttp3 permits request-style TE: trailers in a response. The core's
    // response-specific rule rejects it without invalidating the codec.
    append_http3_wire_headers(wire, {{":status", "200"}, {"te", "trailers"}});
    http3_event_log client;
    const auto result = receive_http3_wire_response(peers, 0, wire, true, client);
    EXPECT_TRUE(result.status_ == ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(has_local_message_error(client, 0));
    EXPECT_TRUE(client.headers_.empty());
    EXPECT_FALSE(client.ended(0));
    EXPECT_FALSE(peers.client_.connection_error().has_value());
    wire.clear();
    append_http3_wire_headers(wire, {{":status", "200"}, {"content-length", "2"}});
    append_http3_wire_frame(wire, 0, "ok");
    EXPECT_TRUE(receive_http3_wire_response(peers, 4, wire, true, client).status_ == ruvia::http3_transport_status::accepted);
    EXPECT_EQ(client.data(4), "ok");
    EXPECT_TRUE(client.ended(4));
}

// RFC 9114 §4.1: a 1xx field section larger than the peer's
// SETTINGS_MAX_FIELD_SECTION_SIZE is a value the caller can answer, and the
// stream can still take its final response.
TEST(Ruvia, http3_interim_response_over_the_peer_field_limit_is_invalid_message) {
    http3_peers peers({}, {.max_field_section_size_ = 256});
    ASSERT_TRUE(peers.bind());
    http3_event_log request;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
    const std::string large(512, 'x');
    const std::array fields{ruvia::http_header_view{"link", large}};
    const ruvia::http_interim_response_head hints(ruvia::http_status::early_hints, std::span<const ruvia::http_header_view>(fields));
    EXPECT_EQ(peers.server_.submit_interim_response_head(0, hints), ruvia::http_submit_status::invalid_message);
    ruvia::http_response response;
    response.status(ruvia::http_status::no_content);
    ASSERT_TRUE(peers.server_.submit_response_head(0, response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response)).has_value());
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.headers_.size(), std::size_t{1});
    EXPECT_TRUE(client.headers_[0].status_ && client.headers_[0].status_->value() == 204);
}

// The streaming head applies the method the stream received: a HEAD
// response ends the stream with its head.
TEST(Ruvia, http3_streaming_response_head_uses_the_received_request_method) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log request;
    ASSERT_TRUE(peers.send_request(0, head_request_head, true, request));
    ruvia::http_response head;
    head.header("content-length", "5");
    const auto submitted = peers.server_.submit_streaming_response_head(0, std::move(head));
    ASSERT_TRUE(submitted.has_value());
    EXPECT_TRUE(submitted->head_disposition() == ruvia::http_response_stream_head_disposition::message_ended);
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.headers_.size(), std::size_t{1});
    EXPECT_TRUE(client.headers_[0].stream_ended_);
    EXPECT_TRUE(client.headers_[0].field("content-length") == "5");
    EXPECT_TRUE(client.ended(0));
}

// RFC 9110 §10.1.1: the first 100 releases content held for
// Expect: 100-continue; a final head while it still waits ends the exchange.
TEST(Ruvia, http3_client_response_heads_carry_request_content_signals) {
    for (const bool continue_first : {true, false}) {
        SCOPED_TRACE(continue_first);
        http3_peers peers;
        ASSERT_TRUE(peers.bind());
        http3_event_log request;
        ASSERT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming(3), .expectation_ = ruvia::http_client_request_expectation::continue_}) == ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_server(request));
        ASSERT_EQ(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints)), ruvia::http_submit_status::accepted);
        if (continue_first) {
            ASSERT_EQ(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::continue_)), ruvia::http_submit_status::accepted);
            ASSERT_EQ(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::continue_)), ruvia::http_submit_status::accepted);
        }
        ruvia::http_response response;
        response.status(ruvia::http_status::no_content);
        ASSERT_TRUE(peers.server_.submit_response_head(0, response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::post, response)).has_value());
        std::vector<std::optional<ruvia::http_client_request_content_signal>> interim_signals;
        std::optional<ruvia::http_client_request_content_signal> final_signal;
        bool final_ended = false;
        ASSERT_TRUE(peers.to_client([&](ruvia::http3_event& event) {
            if (const auto* interim = event.informational_head()) {
                EXPECT_EQ(interim->head().protocol_version(), ruvia::http_protocol_version::http3);
                interim_signals.push_back(interim->request_content_signal());
            } else if (auto* head = event.response_head()) {
                final_signal = head->request_content_signal();
                final_ended = head->stream_ended();
                const auto taken = std::move(*head).take_head();
                EXPECT_EQ(taken.status(), ruvia::http_status::no_content);
            }
        }));
        EXPECT_TRUE(final_ended);
        if (continue_first) {
            ASSERT_EQ(interim_signals.size(), 3U);
            EXPECT_FALSE(interim_signals[0].has_value());
            EXPECT_EQ(interim_signals[1], ruvia::http_client_request_content_signal::continue_);
            EXPECT_FALSE(interim_signals[2].has_value());
            EXPECT_FALSE(final_signal.has_value());
        } else {
            ASSERT_EQ(interim_signals.size(), 1U);
            EXPECT_FALSE(interim_signals[0].has_value());
            EXPECT_TRUE(final_signal == ruvia::http_client_request_content_signal::exchange_complete);
        }
    }
}

// RFC 9220: the HTTP/3 convenience entry sends the negotiation's fields and
// the protocol-neutral validator accepts the server's selection.
TEST(Ruvia, http3_websocket_client_request_round_trips_the_negotiation) {
    http3_peers peers({.enable_connect_protocol_ = true});
    ASSERT_TRUE(peers.bind());
    constexpr std::array<std::string_view, 1> subprotocols{"chat.v1"};
    const ruvia::websocket_client_negotiation negotiation({.subprotocols_ = subprotocols});
    EXPECT_EQ(peers.client_.submit_websocket_request_head(0, negotiation, "https", "example.test", "/ws"), ruvia::http_submit_status::peer_settings_pending);
    http3_event_log settings;
    ASSERT_TRUE(peers.to_client(settings));
    // A duplicate across the negotiation and application fields is still
    // one invalid offer. A rejected offer leaves this stream ID available.
    std::array<ruvia::http_header_view, 40> fields;
    fields.fill(ruvia::http_header_view{"X-Note", "note"});
    fields.front() = ruvia::http_header_view{"User-Agent", "client"};
    fields.back() = ruvia::http_header_view{"Sec-WebSocket-Protocol", "chat.v1"};
    EXPECT_EQ(peers.client_.submit_websocket_request_head(0, negotiation, "https", "example.test", "/ws", fields), ruvia::http_submit_status::invalid_message);

    std::string name = "X-Trace";
    std::string value = "request";
    fields.back() = ruvia::http_header_view{name, value};
    ASSERT_EQ(peers.client_.submit_websocket_request_head(0, negotiation, "https", "example.test", "/ws", fields), ruvia::http_submit_status::accepted);
    name.front() = 'Y';
    value.front() = 'X';
    std::optional<ruvia::http_stream_request_head_event> head;
    ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
        if (auto* received = event.request_head()) {
            head.emplace(std::move(*received));
        }
    }));
    ASSERT_TRUE(head.has_value());
    const auto request = head->build_request();
    EXPECT_EQ(request.header("user-agent"), "client");
    EXPECT_EQ(request.header("x-trace"), "request");
    const auto validation = peers.server_.validate_websocket_handshake(0, request);
    ASSERT_TRUE(validation.has_value());
    ASSERT_TRUE(peers.server_.submit_websocket_handshake(0, request, validation, {.supported_subprotocols_ = subprotocols}).has_value());
    bool validated = false;
    ASSERT_TRUE(peers.to_client([&](ruvia::http3_event& event) {
        if (const auto* response = event.response_head()) {
            const auto selection = ruvia::validate_extended_connect_websocket_client_response(negotiation, response->head(), response->stream_ended() ? ruvia::http_stream_end::end_stream : ruvia::http_stream_end::keep_open);
            validated = selection && selection->selected_subprotocol_ == "chat.v1";
        }
    }));
    EXPECT_TRUE(validated);

    ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.tunnel_ended(0));
    ASSERT_EQ(peers.server_.submit_data(0, "reply", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.data(0), "reply");
    EXPECT_TRUE(client.tunnel_ended(0));
}

TEST(Ruvia, http3_response_submission_validates_method_plan_and_connect_state) {
    {
        http3_peers peers;
        ASSERT_TRUE(peers.bind());
        ASSERT_EQ(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "HEAD", .authority_ = "example.test", .target_ = "/doc"}), ruvia::http_submit_status::accepted);
        http3_event_log server;
        ASSERT_TRUE(peers.to_server(server));

        ruvia::http_response response;
        response.status(ruvia::http_status::ok);
        response.static_body(ruvia::static_text{"hello"});
        const auto mismatched_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
        const auto result = peers.server_.submit_response_head(0, response, mismatched_plan);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error(), ruvia::http_response_head_error::response_plan_mismatch);
    }
    {
        http3_peers peers;
        ASSERT_TRUE(peers.bind());
        ASSERT_EQ(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "example.test:443"}), ruvia::http_submit_status::accepted);
        http3_event_log server;
        ASSERT_TRUE(peers.to_server(server));

        ruvia::http_response ok_response;
        ok_response.status(ruvia::http_status::ok);
        const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::connect, ok_response);
        const auto buffered = peers.server_.submit_response_head(0, ok_response, plan);
        ASSERT_FALSE(buffered.has_value());
        EXPECT_EQ(buffered.error(), ruvia::http_response_head_error::invalid_state);

        const auto streaming = peers.server_.submit_streaming_response_head(0, std::move(ok_response));
        ASSERT_FALSE(streaming.has_value());
        EXPECT_EQ(streaming.error(), ruvia::http_response_head_error::invalid_state);

        ruvia::http_response tunnel_ok;
        tunnel_ok.status(ruvia::http_status::ok);
        EXPECT_EQ(peers.server_.submit_connect_response_head(0, tunnel_ok), ruvia::http_submit_status::accepted);
    }
}

TEST(RuviaHttpPublicApi, http3_fingerprint_collector_formats_settings_and_pseudo_order) {
    ruvia::http3_fingerprint_collector h3_collector;
    h3_collector.observe_frame({
        .observation_sequence_ = 0,
        .stream_id_ = 2,
        .type_ = ruvia::http3_frame_type::settings,
        .payload_length_ = 12,
    });
    h3_collector.observe_field({
        .stream_id_ = 0,
        .section_ = ruvia::http3_field_section_kind::header,
        .phase_ = ruvia::http3_field_observation_phase::begin,
    });
    for (const std::string_view pseudo : {":method", ":authority", ":scheme", ":path"}) {
        h3_collector.observe_field({
            .stream_id_ = 0,
            .section_ = ruvia::http3_field_section_kind::header,
            .phase_ = ruvia::http3_field_observation_phase::field,
            .name_ = pseudo,
            .value_ = "x",
        });
    }
    h3_collector.observe_field({
        .stream_id_ = 0,
        .section_ = ruvia::http3_field_section_kind::header,
        .phase_ = ruvia::http3_field_observation_phase::end,
    });
    EXPECT_TRUE(h3_collector.complete());
    EXPECT_FALSE(h3_collector.failed());
    EXPECT_EQ(h3_collector.fingerprint(), "4:12|0|m,a,s,p");
}

TEST(Ruvia, http3_request_target_policy_preserves_utf8_and_rejects_unsafe_bytes) {
    constexpr std::string_view utf8_path = "/\xE6\x96\x87\xE6\xA1\xA3/[v1]?k=\xE5\x80\xBC|2";
    {
        http3_peers strict_peers;
        ASSERT_TRUE(strict_peers.bind());
        EXPECT_EQ(strict_peers.client_.submit_request_head(0, {.authority_ = "example.test", .target_ = utf8_path}), ruvia::http_submit_status::invalid_message);
        const std::vector<http3_wire_field> fields{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", utf8_path}};
        const auto received = receive_request(strict_peers, fields, true);
        EXPECT_TRUE(rejected(received, strict_peers.server_));
    }
    {
        ruvia::http3_server_options server_opts{.request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8};
        ruvia::http3_client_options client_opts{.request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8};
        http3_peers proxy_peers(server_opts, client_opts);
        ASSERT_TRUE(proxy_peers.bind());
        ASSERT_EQ(proxy_peers.client_.submit_request_head(0, {.authority_ = "example.test", .target_ = utf8_path}), ruvia::http_submit_status::accepted);
        bool saw_request = false;
        std::string received_raw_path;
        std::string received_path;
        std::string received_query;
        ASSERT_TRUE(proxy_peers.to_server([&](const ruvia::http3_event& event) {
            if (const auto* req = event.request_head()) {
                saw_request = true;
                received_raw_path.assign(req->path());
                const auto built = req->build_request();
                received_path.assign(built.path());
                received_query.assign(built.query_string());
            }
        }));
        ASSERT_TRUE(saw_request);
        EXPECT_EQ(received_raw_path, utf8_path);
        EXPECT_EQ(received_path, "/\xE6\x96\x87\xE6\xA1\xA3/[v1]");
        EXPECT_EQ(received_query, "k=\xE5\x80\xBC|2");
    }
    for (const std::string_view bad : {"relative", "/a b", "/a#frag", "/a\\b", "/%ZZ", "/%00", "/\x80"}) {
        ruvia::http3_server_options server_opts{.request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8};
        ruvia::http3_client_options client_opts{.request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8};
        http3_peers proxy_peers(server_opts, client_opts);
        ASSERT_TRUE(proxy_peers.bind());
        const std::vector<http3_wire_field> fields{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", bad}};
        const auto received = receive_request(proxy_peers, fields, true);
        EXPECT_TRUE(rejected(received, proxy_peers.server_)) << bad;
    }
    EXPECT_THROW((void)ruvia::http3_connection::server({.request_target_policy_ = static_cast<ruvia::http_request_target_policy>(99)}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http3_connection::client({.request_target_policy_ = static_cast<ruvia::http_request_target_policy>(99)}), std::invalid_argument);
}

TEST(Ruvia, http3_large_uppercase_outbound_field_names_205_data_discard_and_stream_progress) {
    http3_peers peers({.enable_connect_protocol_ = true});
    ASSERT_TRUE(peers.bind());
    http3_event_log client_log;
    http3_event_log server_log;
    ASSERT_TRUE(peers.to_client(client_log));
    EXPECT_EQ(peers.server_.received_stream_progress(), std::uint64_t{0});

    // The caller can overwrite mixed-case names before QPACK emits the request.
    std::vector<std::string> names;
    std::vector<ruvia::http_header_view> views;
    names.reserve(24);
    views.reserve(24);
    for (std::size_t idx = 0; idx < 24; ++idx) {
        names.push_back("X-Mixed-Case-Long-Header-Name-" + std::to_string(idx));
        views.push_back({names.back(), "val"});
    }
    ASSERT_EQ(peers.client_.submit_request_head(0, {.method_ = "GET", .authority_ = "example.test", .target_ = "/reset-205", .headers_ = views}), ruvia::http_submit_status::accepted);
    for (auto& name : names) {
        std::ranges::fill(name, 'q');
    }
    ASSERT_TRUE(peers.to_server(server_log));
    EXPECT_GT(peers.server_.received_stream_progress(), std::uint64_t{0});
    ASSERT_EQ(server_log.headers_.size(), std::size_t{1});
    EXPECT_EQ(server_log.headers_[0].field("x-mixed-case-long-header-name-0"), std::optional<std::string_view>("val"));
    EXPECT_EQ(server_log.headers_[0].field("x-mixed-case-long-header-name-23"), std::optional<std::string_view>("val"));

    // RFC 9110 §15.3.6: a 205 Reset Content response produces no content on the client,
    // even if an empty DATA frame precedes stream end.
    std::string response_wire;
    const std::array<http3_wire_field, 2> fields{{{":status", "205"}, {"content-length", "0"}}};
    append_http3_wire_headers(response_wire, fields);
    append_http3_wire_frame(response_wire, 0, "");
    ASSERT_EQ(receive_http3_wire(peers.client_, 0, response_wire, true, peers.timestamp_, client_log).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(client_log.data(0).empty());
    EXPECT_TRUE(client_log.ended(0));
}

// The QUIC owner alone decides where DATA credit returns: its receive windows.
TEST(Ruvia, http3_quic_connection_rejects_a_caller_credit_sink) {
    static_assert(![]<typename options_type = ruvia::http3_quic_client_http_options> {
        return requires(options_type options) { options.received_data_credit_sink_; };
    }());
    static_assert(![]<typename options_type = ruvia::http3_quic_server_http_options> {
        return requires(options_type options) { options.received_data_credit_sink_; };
    }());
    static_assert([]<typename options_type = ruvia::http3_server_options> {
        return requires(options_type options) {
            options.received_data_credit_sink_ = static_cast<ruvia::http3_received_data_credit_sink>(nullptr);
        };
    }());
}

TEST(Ruvia, http3_fingerprint_collector_rejects_oversized_frame_without_wraparound) {
    ruvia::http3_fingerprint_collector collector({.max_frames_ = 32, .max_bytes_ = (~std::size_t{0})});
    collector.observe_frame({.stream_id_ = 2, .type_ = ruvia::http3_frame_type::settings, .payload_length_ = 16});
    ASSERT_FALSE(collector.failed());
    collector.observe_frame({.stream_id_ = 2, .type_ = ruvia::http3_frame_type::goaway, .payload_length_ = (~std::uint64_t{0})});
    EXPECT_TRUE(collector.failed());
}

namespace {

int quic_test_client_initial(ngtcp2_conn* conn, void*) noexcept {
    ngtcp2_crypto_ctx ctx{};
    ctx.aead.max_overhead = 16;
    ctx.max_encryption = 9999;
    ctx.max_decryption_failure = 9999;
    ngtcp2_conn_set_initial_crypto_ctx(conn, &ctx);
    ngtcp2_crypto_aead_ctx aead_ctx{};
    ngtcp2_crypto_cipher_ctx hp_ctx{};
    static constexpr std::array<std::uint8_t, 12> iv{};
    static constexpr std::array<std::uint8_t, 16> chlo{1, 0, 0, 12};
    if (ngtcp2_conn_install_initial_key(conn, &aead_ctx, iv.data(), &hp_ctx, &aead_ctx, iv.data(), &hp_ctx, iv.size()) != 0) {
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    return ngtcp2_conn_submit_crypto_data(conn, NGTCP2_ENCRYPTION_LEVEL_INITIAL, chlo.data(), chlo.size()) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
}

int quic_test_recv_client_initial(ngtcp2_conn*, const ngtcp2_cid*, void*) noexcept {
    return 0;
}

int quic_test_recv_crypto_data(ngtcp2_conn*, ngtcp2_encryption_level, std::uint64_t, const std::uint8_t*, std::size_t, void*) noexcept {
    return 0;
}

int quic_test_recv_retry(ngtcp2_conn*, const ngtcp2_pkt_hd*, void*) noexcept {
    return 0;
}

int quic_test_encrypt(std::uint8_t* dest, const ngtcp2_crypto_aead*, const ngtcp2_crypto_aead_ctx*, const std::uint8_t* plaintext, std::size_t plaintextlen, const std::uint8_t*, std::size_t, const std::uint8_t*, std::size_t) noexcept {
    if (plaintextlen != 0) {
        std::memcpy(dest, plaintext, plaintextlen);
    }
    std::memset(dest + plaintextlen, 0, 16);
    return 0;
}

int quic_test_decrypt(std::uint8_t* dest, const ngtcp2_crypto_aead*, const ngtcp2_crypto_aead_ctx*, const std::uint8_t* ciphertext, std::size_t ciphertextlen, const std::uint8_t*, std::size_t, const std::uint8_t*, std::size_t) noexcept {
    if (ciphertextlen != 0) {
        std::memcpy(dest, ciphertext, ciphertextlen);
    }
    return 0;
}

int quic_test_hp_mask(std::uint8_t* dest, const ngtcp2_crypto_cipher*, const ngtcp2_crypto_cipher_ctx*, const std::uint8_t*) noexcept {
    std::memset(dest, 0, 5);
    return 0;
}

int quic_test_update_key(ngtcp2_conn*, std::uint8_t*, std::uint8_t*, ngtcp2_crypto_aead_ctx*, std::uint8_t*, ngtcp2_crypto_aead_ctx*, std::uint8_t*, const std::uint8_t*, const std::uint8_t*, std::size_t, void*) noexcept {
    return 0;
}

void quic_test_delete_aead_ctx(ngtcp2_conn*, ngtcp2_crypto_aead_ctx*, void*) noexcept {}

void quic_test_delete_cipher_ctx(ngtcp2_conn*, ngtcp2_crypto_cipher_ctx*, void*) noexcept {}

int quic_test_version_negotiation(ngtcp2_conn*, std::uint32_t, const ngtcp2_cid*, void*) noexcept {
    return 0;
}

int quic_test_get_path_challenge_data2(ngtcp2_conn*, ngtcp2_path_challenge_data* data, void*) noexcept {
    std::memset(data->data, 0x22, sizeof(data->data));
    return 0;
}

void quic_test_rand(std::uint8_t* dest, std::size_t size, const ngtcp2_rand_ctx*) noexcept {
    std::memset(dest, 0x33, size);
}

void install_quic_test_client_crypto(ngtcp2_callbacks& callbacks) noexcept {
    callbacks.client_initial = quic_test_client_initial;
    callbacks.recv_crypto_data = quic_test_recv_crypto_data;
    callbacks.recv_retry = quic_test_recv_retry;
    callbacks.encrypt = quic_test_encrypt;
    callbacks.decrypt = quic_test_decrypt;
    callbacks.hp_mask = quic_test_hp_mask;
    callbacks.update_key = quic_test_update_key;
    callbacks.delete_crypto_aead_ctx = quic_test_delete_aead_ctx;
    callbacks.delete_crypto_cipher_ctx = quic_test_delete_cipher_ctx;
    callbacks.version_negotiation = quic_test_version_negotiation;
    callbacks.get_path_challenge_data2 = quic_test_get_path_challenge_data2;
    callbacks.rand = quic_test_rand;
}

void install_quic_test_server_crypto(ngtcp2_callbacks& callbacks) noexcept {
    callbacks.recv_client_initial = quic_test_recv_client_initial;
    callbacks.recv_crypto_data = quic_test_recv_crypto_data;
    callbacks.encrypt = quic_test_encrypt;
    callbacks.decrypt = quic_test_decrypt;
    callbacks.hp_mask = quic_test_hp_mask;
    callbacks.update_key = quic_test_update_key;
    callbacks.delete_crypto_aead_ctx = quic_test_delete_aead_ctx;
    callbacks.delete_crypto_cipher_ctx = quic_test_delete_cipher_ctx;
    callbacks.version_negotiation = quic_test_version_negotiation;
    callbacks.get_path_challenge_data2 = quic_test_get_path_challenge_data2;
    callbacks.rand = quic_test_rand;
}

bool quic_test_get_new_cid(ruvia::quic_cid& cid, ruvia::http3_quic_stateless_reset_token& token, std::size_t cid_size, void*) noexcept {
    std::array<std::byte, ruvia::quic_cid::max_bytes> bytes{};
    bytes.fill(std::byte{0x44});
    cid = ruvia::quic_cid(std::span<const std::byte>(bytes.data(), cid_size));
    token.fill(std::byte{0x55});
    return true;
}

}  // namespace

TEST(Ruvia, http3_quic_connection_validates_transport_options) {
    using namespace std::chrono_literals;
    constexpr std::array<std::byte, 8> cid_a{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8}};
    constexpr std::array<std::byte, 8> cid_b{std::byte{9}, std::byte{10}, std::byte{11}, std::byte{12}, std::byte{13}, std::byte{14}, std::byte{15}, std::byte{16}};
    constexpr std::array<std::byte, 8> cid_orig{std::byte{21}, std::byte{22}, std::byte{23}, std::byte{24}, std::byte{25}, std::byte{26}, std::byte{27}, std::byte{28}};
    const ruvia::http3_quic_path client_path{
        .local_ = ruvia::ip_endpoint(ruvia::ip_address::ipv4({127, 0, 0, 1}), ruvia::port_number{12345}),
        .remote_ = ruvia::ip_endpoint(ruvia::ip_address::ipv4({127, 0, 0, 1}), ruvia::port_number{443}),
    };
    const ruvia::http3_quic_path server_path{
        .local_ = client_path.remote_,
        .remote_ = client_path.local_,
    };

    const ruvia::http3_quic_client_options valid_client{
        .configure_crypto_callbacks_ = install_quic_test_client_crypto,
        .owner_callbacks_ = {.get_new_connection_id_ = quic_test_get_new_cid},
        .source_connection_id_ = ruvia::quic_cid(cid_a),
        .destination_connection_id_ = ruvia::quic_cid(cid_b),
        .initial_path_ = client_path,
        .initial_timestamp_ = 1'000'000'000ULL,
        .handshake_timeout_ = std::nullopt,
        .idle_timeout_ = std::nullopt,
    };
    auto valid_client_conn = ruvia::http3_quic_connection::client(valid_client);
    EXPECT_FALSE(valid_client_conn.handshake_completed());
    EXPECT_EQ(valid_client_conn.receive_datagram(client_path, 256, {}, valid_client.initial_timestamp_).status_, ruvia::http3_quic_status::invalid_state);

    auto bad_transport = valid_client;
    for (const auto size : {1199U, 65528U}) {
        bad_transport.max_udp_payload_size_ = size;
        EXPECT_THROW((void)ruvia::http3_quic_connection::client(bad_transport), std::invalid_argument);
    }
    bad_transport = valid_client;
    bad_transport.initial_max_streams_uni_ = (std::uint64_t{1} << 60) + 1;
    EXPECT_THROW((void)ruvia::http3_quic_connection::client(bad_transport), std::invalid_argument);
    bad_transport = valid_client;
    bad_transport.initial_max_data_ = std::uint64_t{1} << 62;
    EXPECT_THROW((void)ruvia::http3_quic_connection::client(bad_transport), std::invalid_argument);
    bad_transport = valid_client;
    bad_transport.configure_crypto_callbacks_ = install_quic_test_server_crypto;
    EXPECT_THROW((void)ruvia::http3_quic_connection::client(bad_transport), std::invalid_argument);

    for (const auto non_positive : {0ns, -1ns}) {
        auto bad_client_handshake = valid_client;
        bad_client_handshake.handshake_timeout_ = non_positive;
        EXPECT_THROW((void)ruvia::http3_quic_connection::client(bad_client_handshake), std::invalid_argument);

        auto bad_client_idle = valid_client;
        bad_client_idle.idle_timeout_ = non_positive;
        EXPECT_THROW((void)ruvia::http3_quic_connection::client(bad_client_idle), std::invalid_argument);
    }

    ruvia::http3_quic_stateless_reset_token server_reset_token{};
    server_reset_token.fill(std::byte{0x77});
    const ruvia::http3_quic_server_options valid_server{
        .configure_crypto_callbacks_ = install_quic_test_server_crypto,
        .owner_callbacks_ = {.get_new_connection_id_ = quic_test_get_new_cid},
        .source_connection_id_ = ruvia::quic_cid(cid_b),
        .destination_connection_id_ = ruvia::quic_cid(cid_a),
        .original_destination_connection_id_ = ruvia::quic_cid(cid_orig),
        .stateless_reset_token_ = server_reset_token,
        .initial_path_ = server_path,
        .initial_timestamp_ = 1'000'000'000ULL,
        .handshake_timeout_ = std::nullopt,
        .idle_timeout_ = std::nullopt,
    };
    const auto valid_server_conn = ruvia::http3_quic_connection::server(valid_server);
    EXPECT_FALSE(valid_server_conn.handshake_completed());

    for (const auto non_positive : {0ns, -1ns}) {
        auto bad_server_handshake = valid_server;
        bad_server_handshake.handshake_timeout_ = non_positive;
        EXPECT_THROW((void)ruvia::http3_quic_connection::server(bad_server_handshake), std::invalid_argument);

        auto bad_server_idle = valid_server;
        bad_server_idle.idle_timeout_ = non_positive;
        EXPECT_THROW((void)ruvia::http3_quic_connection::server(bad_server_idle), std::invalid_argument);
    }
}

TEST(Ruvia, http3_stop_sending_and_reset_callbacks_abort_partial_header_block_and_writes) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log server_log;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server_log));
    ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
    http3_event_log client_log;
    ASSERT_TRUE(peers.to_client(client_log));

    // Open a POST request stream on 4 beyond a subsequent GOAWAY cutoff, leaving
    // both send and receive sides open, then begin a partial response header block.
    const ruvia::http_request_head_view post_head{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming(16)};
    ASSERT_EQ(peers.client_.submit_request_head(4, post_head), ruvia::http_submit_status::accepted);
    std::string response_wire;
    append_http3_wire_headers(response_wire, {{":status", "200"}, {"x-partial", "header-section"}});
    const std::size_t split = response_wire.size() / 2;
    ASSERT_EQ(peers.client_.read_stream(4, std::as_bytes(std::span(response_wire.data(), split)), ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.client_.header_block_in_progress());

    // Final GOAWAY(4) aborts unprocessed stream 4 via report_goaway_unprocessed,
    // abandoning the partial header block and closing the send side.
    ASSERT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
    client_log.clear();
    ASSERT_TRUE(peers.to_client(client_log));
    EXPECT_TRUE(has_local_cancel(client_log, 4, ruvia::http3_transport_action::stop_sending));
    EXPECT_TRUE(has_local_cancel(client_log, 4, ruvia::http3_transport_action::reset_stream));
    EXPECT_FALSE(peers.client_.header_block_in_progress());

    client_log.clear();
    ASSERT_EQ(receive_http3_wire(peers.client_, 4, std::string_view(response_wire).substr(split), true, peers.timestamp_, client_log).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(client_log.headers_.empty());
    EXPECT_EQ(peers.client_.submit_data(4, "after-reset").status_, ruvia::http_data_submit_status::closed);

    // Receiving a request above the drained cutoff drives nghttp3's
    // stop_sending_callback and reset_stream_callback directly on the server.
    std::string post_wire;
    append_http3_wire_headers(post_wire, {{":method", "POST"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/rejected"}});
    server_log.clear();
    ASSERT_EQ(receive_http3_wire(peers.server_, 4, post_wire, false, peers.timestamp_, server_log).status_, ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(peers.server_.header_block_in_progress());
    bool server_stop_sending = false;
    bool server_reset_stream = false;
    for (const auto& action : server_log.transport_actions_) {
        if (action.stream_id() == 4 && action.origin() == ruvia::http3_transport_action_origin::local && action.error() == ruvia::http3_error_code::request_rejected) {
            server_stop_sending = server_stop_sending || action.action() == ruvia::http3_transport_action::stop_sending;
            server_reset_stream = server_reset_stream || action.action() == ruvia::http3_transport_action::reset_stream;
        }
    }
    EXPECT_TRUE(server_stop_sending);
    EXPECT_TRUE(server_reset_stream);
}

TEST(Ruvia, http3_connection_exposes_native_memory_budget_and_unified_data_end_stream) {
    EXPECT_THROW((void)ruvia::http3_connection::server({.max_native_memory_bytes_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http3_connection::server({.max_native_memory_bytes_ = 64}), std::bad_alloc);

    http3_peers peers({.max_native_memory_bytes_ = 512 * 1024}, {.max_stream_output_bytes_ = 4, .max_native_memory_bytes_ = 512 * 1024});
    EXPECT_GT(peers.server_.live_native_memory_bytes(), 0U);
    EXPECT_GT(peers.client_.live_native_memory_bytes(), 0U);
    ASSERT_TRUE(peers.bind());

    constexpr std::array upload_headers{ruvia::http_header_view{"Content-Type", "application/octet-stream"}};
    const ruvia::http_request_head_view upload{
        .method_ = "POST",
        .authority_ = "example.test",
        .target_ = "/upload",
        .headers_ = upload_headers,
        .content_ = ruvia::http_request_content_plan::streaming(5),
    };
    ASSERT_EQ(peers.client_.submit_request_head(0, upload), ruvia::http_submit_status::accepted);
    // Backpressured submit_data with end_stream must not mark stream ended prematurely.
    const auto partial = peers.client_.submit_data(0, "hello", ruvia::http_stream_end::end_stream);
    EXPECT_EQ(partial.status_, ruvia::http_data_submit_status::backpressured);
    EXPECT_EQ(partial.consumed_bytes_, std::size_t{4});

    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(0), "hell");
    EXPECT_FALSE(server.ended(0));

    const auto remainder = peers.client_.submit_data(0, "o", ruvia::http_stream_end::end_stream);
    EXPECT_EQ(remainder.status_, ruvia::http_data_submit_status::complete);
    EXPECT_EQ(remainder.consumed_bytes_, std::size_t{1});
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(0), "hello");
    EXPECT_TRUE(server.ended(0));

    // Empty terminal submit_data finishes an open unbounded stream cleanly.
    const ruvia::http_request_head_view second_upload{
        .method_ = "POST",
        .authority_ = "example.test",
        .target_ = "/empty-end",
        .headers_ = upload_headers,
        .content_ = ruvia::http_request_content_plan::streaming(),
    };
    ASSERT_EQ(peers.client_.submit_request_head(4, second_upload), ruvia::http_submit_status::accepted);
    const auto empty_end = peers.client_.submit_data(4, "", ruvia::http_stream_end::end_stream);
    EXPECT_EQ(empty_end.status_, ruvia::http_data_submit_status::complete);
    EXPECT_EQ(empty_end.consumed_bytes_, std::size_t{0});
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.ended(4));
}

TEST(Ruvia, http3_inbound_rejects_invalid_request_and_response_fields_incrementally) {
    http3_observation observation;
    http3_peers peers({.field_observer_ = &http3_observation::field, .observer_context_ = &observation});
    ASSERT_TRUE(peers.bind());

    const std::string trailing_noise(512, 'z');
    const std::array invalid_request{
        http3_wire_field{":method", "GET"},
        http3_wire_field{":scheme", "https"},
        http3_wire_field{":authority", "example.test"},
        http3_wire_field{":path", "/"},
        http3_wire_field{"host", "mismatch.test"},
        http3_wire_field{"x-trailing", trailing_noise},
    };
    const auto rejected_req = receive_request(peers, invalid_request, true, 0);
    EXPECT_TRUE(rejected(rejected_req, peers.server_, 0));
    EXPECT_FALSE(peers.server_.header_block_in_progress());
    EXPECT_FALSE(peers.server_.connection_error().has_value());
    ASSERT_EQ(observation.fields_.size(), invalid_request.size() + 2);
    for (std::size_t i = 0; i < invalid_request.size(); ++i) {
        EXPECT_EQ(observation.fields_[i + 1].field_index_, i);
    }
    EXPECT_EQ(observation.fields_.back().phase_, ruvia::http3_field_observation_phase::end);
    EXPECT_EQ(observation.fields_.back().field_index_, invalid_request.size());

    // The trailing field fits alone, not with the already rejected prefix.
    http3_peers limited({.max_field_section_size_ = 600});
    ASSERT_TRUE(limited.bind());
    const auto excessive = receive_request(limited, invalid_request, true);
    EXPECT_EQ(excessive.result_.status_, ruvia::http3_transport_status::protocol_error);
    EXPECT_EQ(limited.server_.connection_error(), ruvia::http3_error_code::excessive_load);

    // Client also rejects invalid response field before end_headers while keeping connection usable.
    ASSERT_EQ(peers.client_.submit_request_head(4, get_request_head), ruvia::http_submit_status::accepted);
    http3_event_log server_log;
    ASSERT_TRUE(peers.to_server(server_log));
    EXPECT_TRUE(server_log.ended(4));

    std::string bad_response_wire;
    append_http3_wire_headers(bad_response_wire, {{":status", "200"}, {"te", "trailers"}, {"x-tail", trailing_noise}});
    http3_event_log client_log;
    const auto client_res = receive_http3_wire(peers.client_, 4, bad_response_wire, true, peers.timestamp_, client_log);
    EXPECT_EQ(client_res.status_, ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(peers.client_.header_block_in_progress());
    EXPECT_FALSE(peers.client_.connection_error().has_value());
    EXPECT_FALSE(client_log.names_message(4));
    EXPECT_TRUE(has_local_message_error(client_log, 4));
}

TEST(Ruvia, http3_quic_next_datagram_writes_directly_into_caller_span) {
    const std::array<std::byte, 8> cid_a{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8}};
    const std::array<std::byte, 8> cid_b{std::byte{9}, std::byte{10}, std::byte{11}, std::byte{12}, std::byte{13}, std::byte{14}, std::byte{15}, std::byte{16}};
    const ruvia::http3_quic_path client_path{
        .local_ = ruvia::ip_endpoint(ruvia::ip_address::ipv4({127, 0, 0, 1}), ruvia::port_number(12345)),
        .remote_ = ruvia::ip_endpoint(ruvia::ip_address::ipv4({127, 0, 0, 1}), ruvia::port_number(443)),
    };
    auto client = ruvia::http3_quic_connection::client({
        .configure_crypto_callbacks_ = install_quic_test_client_crypto,
        .owner_callbacks_ = {.get_new_connection_id_ = quic_test_get_new_cid},
        .source_connection_id_ = ruvia::quic_cid(cid_a),
        .destination_connection_id_ = ruvia::quic_cid(cid_b),
        .initial_path_ = client_path,
        .initial_timestamp_ = 1'000'000'000ULL,
    });
    const auto empty_result = client.next_datagram({}, 1'000'000'000ULL);
    EXPECT_EQ(empty_result.status_, ruvia::http3_quic_status::invalid_state);

    std::array<std::byte, 1350> packet_buf{};
    const auto initial = client.next_datagram(packet_buf, 1'000'000'000ULL);
    EXPECT_EQ(initial.status_, ruvia::http3_quic_status::accepted);
    EXPECT_GT(initial.written_bytes_, 0U);
    EXPECT_LE(initial.written_bytes_, packet_buf.size());
    EXPECT_EQ(initial.path_, client_path);

    const ruvia::byte_view initial_packet(packet_buf.data(), initial.written_bytes_);
    const auto decoded_initial = ruvia::decode_quic_initial_packet(initial_packet);
    ASSERT_TRUE(decoded_initial.has_value());
    EXPECT_NE(decoded_initial->version_, 0U);
    EXPECT_EQ(decoded_initial->dcid_, ruvia::quic_cid(cid_b));
    EXPECT_EQ(decoded_initial->scid_, ruvia::quic_cid(cid_a));
    EXPECT_TRUE(decoded_initial->token_.empty());

    // RFC 9000 §14.1: client UDP datagrams carrying Initial packets must be at least 1200 bytes.
    EXPECT_FALSE(ruvia::decode_quic_initial_packet(ruvia::byte_view{}).has_value());
    EXPECT_FALSE(ruvia::decode_quic_initial_packet(initial_packet.subspan(0, 1199)).has_value());

    // Short header packet (bit 7 clear) and Handshake long header packet are not Initial packets.
    auto short_header = packet_buf;
    short_header[0] &= std::byte{0x7f};
    EXPECT_FALSE(ruvia::decode_quic_initial_packet(ruvia::byte_view(short_header.data(), initial.written_bytes_)).has_value());

    auto handshake_header = packet_buf;
    handshake_header[0] = (handshake_header[0] & std::byte{0xcf}) | std::byte{0x20};
    EXPECT_FALSE(ruvia::decode_quic_initial_packet(ruvia::byte_view(handshake_header.data(), initial.written_bytes_)).has_value());
}

TEST(Ruvia, http3_connection_rejects_zero_max_field_section_size) {
    EXPECT_THROW((void)ruvia::http3_connection::server({.max_field_section_size_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http3_connection::client({.max_field_section_size_ = 0}), std::invalid_argument);
}

TEST(Ruvia, http3_malformed_response_with_fin_publishes_stream_closed_and_qpack_cancellation) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    http3_event_log server_log;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server_log));
    ASSERT_TRUE(peers.send_request(4, get_request_head, true, server_log));

    // Stream 0: malformed response delivered with FIN, followed by transport close_stream
    // without QUIC RX/TX application error flags (both FINs already observed on wire).
    std::string bad_fin_wire;
    append_http3_wire_headers(bad_fin_wire, {{":status", "200"}, {"te", "trailers"}});
    http3_event_log client_log;
    EXPECT_EQ(receive_http3_wire(peers.client_, 0, bad_fin_wire, true, peers.timestamp_, client_log).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(has_local_message_error(client_log, 0));
    EXPECT_TRUE(client_log.closes_.empty());

    ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    while (auto event = peers.client_.next_event()) {
        client_log(*event);
    }
    ASSERT_EQ(client_log.closes_.size(), 1U);
    EXPECT_EQ(client_log.closes_[0].stream_id(), ruvia::http_stream_id{0});
    EXPECT_EQ(client_log.closes_[0].try_http3_error(), std::optional{ruvia::http3_error_code::message_error});
    EXPECT_EQ(client_log.closes_[0].source(), ruvia::http_stream_close_source::local);

    // Stream 4: mid-stream malformed response without FIN notifies nghttp3 read shutdown.
    http3_event_log open_log;
    EXPECT_EQ(receive_http3_wire(peers.client_, 4, bad_fin_wire, false, peers.timestamp_, open_log).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(has_local_message_error(open_log, 4));
    EXPECT_FALSE(peers.client_.connection_error().has_value());
}

TEST(Ruvia, http3_qpack_cancel_overflow_poisoning_is_reported) {
    http3_peers peers;
    ASSERT_TRUE(peers.bind());
    std::string bad_wire;
    append_http3_wire_headers(bad_wire, {{":status", "200"}, {"te", "trailers"}});

    // nghttp3 buffers QPACK decoder-stream cancellation instructions until the
    // QUIC owner consumes them. Once that bounded buffer is full, a further
    // stream rejection returns NGHTTP3_ERR_QPACK_FATAL.
    constexpr std::size_t max_rejected_streams = 1024;
    bool connection_failed = false;
    for (std::size_t index = 0; index < max_rejected_streams; ++index) {
        const auto stream_id = static_cast<ruvia::http_stream_id>(index * 4);
        ASSERT_EQ(peers.client_.submit_request_head(stream_id, get_request_head), ruvia::http_submit_status::accepted);
        http3_event_log client_log;
        const auto result = receive_http3_wire(peers.client_, stream_id, bad_wire, true, peers.timestamp_, client_log);
        if (peers.client_.connection_error()) {
            EXPECT_EQ(result.status_, ruvia::http3_transport_status::protocol_error);
            // nghttp3 maps its local QPACK output-buffer fatal error to
            // H3_INTERNAL_ERROR rather than H3_QPACK_DECOMPRESSION_FAILED.
            EXPECT_EQ(result.error_code_, ruvia::http3_error_code::internal_error);
            connection_failed = true;
            break;
        }
        EXPECT_EQ(result.status_, ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(has_local_message_error(client_log, stream_id));
    }
    EXPECT_TRUE(connection_failed);
    EXPECT_EQ(peers.client_.connection_error(), ruvia::http3_error_code::internal_error);
}
