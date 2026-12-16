#pragma once

// In-memory HTTP/3 peer pair for codec tests. QUIC is replaced by an ordered,
// lossless byte relay: every stream byte one codec emits is delivered to its
// peer in order and, unless the test withholds it, acknowledged immediately.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/http3_connection.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"

namespace ruvia::test::http3 {

// Stream data delivered to the peer whose QUIC acknowledgement has not been
// reported back to the sending codec yet.
struct http3_withheld_acknowledgement final {
    ruvia::http_stream_id stream_id_{0};
    std::size_t bytes_{0};
};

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

[[nodiscard]] bool acknowledge_http3(ruvia::http3_connection& source, const std::vector<http3_withheld_acknowledgement>& withheld);

struct http3_field_record final {
    std::string name_;
    std::string value_;
};

[[nodiscard]] std::optional<std::string_view> find_http3_field(std::span<const http3_field_record> fields, std::string_view name) noexcept;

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
    void operator()(const ruvia::http3_event& event);
    void record_request_head(const ruvia::http_stream_request_head_event& head);
    void record_response_head(ruvia::http_stream_id stream_id, const ruvia::http_client_response_head& head, bool stream_ended);

    [[nodiscard]] std::string data(ruvia::http_stream_id stream_id) const;
    [[nodiscard]] const http3_message_end_record* end(ruvia::http_stream_id stream_id) const noexcept;
    [[nodiscard]] bool ended(ruvia::http_stream_id stream_id) const noexcept;
    [[nodiscard]] bool tunnel_ended(ruvia::http_stream_id stream_id) const noexcept;

    // Any event that names `stream_id`, other than transport actions.
    [[nodiscard]] bool names_message(ruvia::http_stream_id stream_id) const noexcept;

    void clear();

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
    enum class control_streams : std::uint8_t { bound,
        unbound };

    explicit http3_peers(ruvia::http3_server_options server_options = {}, ruvia::http3_client_options client_options = {}, control_streams streams = control_streams::bound);

    void bind();

    template <typename event_consumer_type>
    [[nodiscard]] bool to_server(event_consumer_type&& consume) {
        return relay_http3(client_, server_, std::forward<event_consumer_type>(consume), timestamp_);
    }

    template <typename event_consumer_type>
    [[nodiscard]] bool to_client(event_consumer_type&& consume, std::vector<http3_withheld_acknowledgement>* withheld = nullptr) {
        return relay_http3(server_, client_, std::forward<event_consumer_type>(consume), timestamp_, withheld);
    }

    // Submits a request head on `stream_id` and delivers it to the server.
    [[nodiscard]] bool send_request(ruvia::http_stream_id stream_id, ruvia::http_request_head_view head, bool end_stream, http3_event_log& server_log);

    ruvia::http3_connection client_;
    ruvia::http3_connection server_;
    std::uint64_t timestamp_{1};
};

struct http3_credit_sink final {
    static void record(void* context, ruvia::http_stream_id stream_id, std::size_t bytes) noexcept;
    [[nodiscard]] std::size_t total(ruvia::http_stream_id stream_id) const noexcept;

    std::vector<std::pair<ruvia::http_stream_id, std::size_t>> returned_;
};

struct http3_observation final {
    static void frame(void* context, const ruvia::http3_frame_metadata& metadata) noexcept;
    static void field(void* context, const ruvia::http3_field_metadata& metadata) noexcept;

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

// Raw HTTP/3 request and response stream bytes for codec tests that must
// reach the receiving codec with field sections its peer API never sends.

// RFC 9204 §4.1.1 prefixed integer.
void append_qpack_integer(std::string& bytes, std::size_t value, unsigned prefix_bits, unsigned tag);
void append_quic_varint(std::string& bytes, std::uint64_t value);
void append_http3_wire_frame(std::string& bytes, std::uint64_t type, std::string_view payload);

// One field line exactly as the wire carries it.
struct http3_wire_field final {
    std::string_view name_;
    std::string_view value_;
};

// RFC 9204 §4.5.6: literal names and values, without dynamic table
// references or Huffman coding, exercise the real decoder with arbitrary
// HTTP semantics.
void append_http3_wire_headers(std::string& bytes, std::span<const http3_wire_field> fields);
void append_http3_wire_headers(std::string& bytes, std::initializer_list<http3_wire_field> fields);

// Feeds raw stream bytes to `receiver` and logs the events they produced.
[[nodiscard]] ruvia::http3_transport_result receive_http3_wire(ruvia::http3_connection& receiver, ruvia::http_stream_id stream_id, std::string_view bytes, bool fin, std::uint64_t& timestamp, http3_event_log& log);

[[nodiscard]] bool has_local_message_error(const http3_event_log& log, ruvia::http_stream_id stream_id);

// A malformed message is answered with H3_MESSAGE_ERROR (RFC 9114 §4.1.2).
// nghttp3 read errors are connection-fatal: its documented API forbids
// further calls except destruction. Codec validation resets only the stream,
// with local STOP_SENDING and RESET_STREAM.
[[nodiscard]] bool rejected_http3_message(const ruvia::http3_transport_result& result, const ruvia::http3_connection& connection, const http3_event_log& log, ruvia::http_stream_id stream_id);

[[nodiscard]] bool has_local_cancel(const http3_event_log& log, ruvia::http_stream_id stream_id, ruvia::http3_transport_action action);

inline constexpr ruvia::http_request_head_view get_request_head{.authority_ = "example.test", .target_ = "/resource"};

[[nodiscard]] tl::expected<ruvia::http_buffered_response_write_plan, ruvia::http_response_head_error> submit_no_content_response(ruvia::http3_connection& connection, ruvia::http_stream_id stream_id);

struct received_request final {
    ruvia::http3_transport_result result_;
    http3_event_log log_;
    std::optional<ruvia::http_stream_request_head_event> head_;
};

// Sends `fields` verbatim as the HEADERS frame of request stream
// `stream_id`, which ends with it when `stream_ended`, and keeps what the
// server published. The wire reaches field sections a client never sends.
[[nodiscard]] received_request receive_request(http3_peers& peers, std::span<const http3_wire_field> fields, bool stream_ended, ruvia::http_stream_id stream_id = 0);

// A malformed request is a stream error of type H3_MESSAGE_ERROR (RFC 9114
// §4.1.2) that no message event reveals.
[[nodiscard]] bool rejected(const received_request& received, const ruvia::http3_connection& server, ruvia::http_stream_id stream_id = 0);

}  // namespace ruvia::test::http3
