#pragma once

#include <array>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/borrowed_text.h"
#include "ruvia/checked_integer.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_protocol.h"

namespace ruvia {
// Each WebSocket connection buffer: transport input, pending output,
// compressed outbound payload and decompressed inbound message.
inline constexpr std::size_t websocket_retained_buffer_bytes = std::size_t{16} * 1024;

// Transport read that waits for the next frame on a server WebSocket
// connection whose recent frames were small. It bounds the read storage an
// idle connection holds; a larger frame grows the buffer on demand.
inline constexpr std::size_t websocket_idle_read_bytes = 512;

// awaiting_peer_eof: a client completed the close handshake and, per RFC 6455
// section 7.1.1, leaves closing the transport to the server. Its driver keeps
// reading (next_event() discards input) until notify_transport_eof(), which
// leads to the transport-end plan; if no EOF arrives within a reasonable time
// the client may close first, through abort().
enum class websocket_liveness_mode : std::uint8_t { open,
    awaiting_peer_close,
    awaiting_peer_eof,
    inactive };

namespace detail {
struct websocket_close_code_policy final {
    static constexpr bool implicit_conversion = false;
    static constexpr const char* invalid_value_message = "invalid WebSocket Close status code";

    template <detail::standard_integer integer_type>
    [[nodiscard]] static constexpr bool is_valid_value(integer_type value) noexcept {
        return (std::cmp_greater_equal(value, 1000) && std::cmp_less_equal(value, 1003)) || (std::cmp_greater_equal(value, 1007) && std::cmp_less_equal(value, 1014)) || (std::cmp_greater_equal(value, 3000) && std::cmp_less_equal(value, 4999));
    }
};
}  // namespace detail

// The supported Close status space from RFC 6455 section 7.4 and the IANA
// WebSocket Close Code registry. Role-specific restrictions remain with the
// connection. Local-only sentinel codes such as 1005/1006 are not wire values.
class websocket_close_code final : public checked_integer<websocket_close_code, std::uint16_t, detail::websocket_close_code_policy> {
public:
    using checked_integer::checked_integer;
};

static_assert(std::is_trivially_copyable_v<websocket_close_code>);
static_assert(sizeof(websocket_close_code) == sizeof(std::uint16_t));

namespace websocket_close_status {
inline constexpr auto normal_closure = websocket_close_code(1000);
inline constexpr auto going_away = websocket_close_code(1001);
inline constexpr auto internal_error = websocket_close_code(1011);
}  // namespace websocket_close_status

enum class websocket_opcode : std::uint8_t { text = 0x1,
    binary = 0x2,
    close = 0x8,
    ping = 0x9,
    pong = 0xA };
// Exact RFC 7692 negotiation, including independent sender dictionaries and
// windows. Omitted max-window parameters imply 15; presence also controls the
// negotiated extension's wire metadata.
struct websocket_compression final {
    bool enabled_{false};
    bool server_no_context_takeover_{true};
    bool client_no_context_takeover_{true};
    std::optional<int> server_max_window_bits_{};
    std::optional<int> client_max_window_bits_{};
    bool operator==(const websocket_compression&) const = default;
};

// zlib parameters of an endpoint's permessage-deflate deflater, which RFC 7692
// leaves to the sender: compression level (0-9) and memLevel (1-9). Only a
// direction negotiated with context takeover keeps a private deflater, created
// on its first compressed message: directions without takeover (the default)
// share the worker's codecs, which use zlib's default memLevel, and allocate no
// codec state per connection. memLevel sizes the hash heads plus pending
// buffer at 2^(memLevel + 9) bytes on top of the 128 KiB window and history of
// a 15-bit window: 128 KiB at 8, 8 KiB at 4, so 4 saves 120 KiB per takeover
// connection at a lower ratio.
struct websocket_zlib_options final {
    int compression_level_{6};
    int mem_level_{8};
};

// The one range check of websocket_zlib_options; throws
// std::invalid_argument outside zlib's ranges.
inline void validate_websocket_zlib_options(websocket_zlib_options config) {
    if (config.compression_level_ < 0 || config.compression_level_ > 9) {
        throw std::invalid_argument("WebSocket compression level must be between 0 and 9");
    }
    if (config.mem_level_ < 1 || config.mem_level_ > 9) {
        throw std::invalid_argument("WebSocket deflate memory level must be between 1 and 9");
    }
}

// Server permessage-deflate policy.
struct websocket_server_deflate_options final {
    bool enabled_{true};
    // Opt-in: never mix secrets and attacker-controlled content in one dictionary.
    // A peer requesting no-context-takeover still receives independent messages.
    bool context_takeover_{false};
    websocket_zlib_options deflater_{};
};

// Client permessage-deflate offer. compression_ holds the offered extension
// parameters (RFC 7692 section 7.1); offer_client_max_window_bits_ adds the
// valueless client_max_window_bits that lets the server pick the client window
// (section 7.1.2.2) and is required when compression_.client_max_window_bits_
// is set.
struct websocket_client_deflate_offer final {
    websocket_compression compression_{};
    bool offer_client_max_window_bits_{true};
    websocket_zlib_options deflater_{};
};

class websocket_message final {
public:
    // Construct a zero-copy message over caller-owned payload storage, rejecting
    // direct owning temporaries. Keep that storage alive and unchanged until the
    // view, or a send operation borrowing it, is no longer in use.
    [[nodiscard]] static constexpr websocket_message borrow(websocket_opcode opcode, borrowed_text payload_value RUVIA_LIFETIMEBOUND) noexcept {
        return websocket_message(opcode, payload_value.view());
    }

    template <typename bytes_type>
        requires(!std::convertible_to<bytes_type&&, borrowed_text> && std::convertible_to<bytes_type&&, borrowed_bytes>)
    [[nodiscard]] static websocket_message borrow(websocket_opcode opcode, bytes_type&& payload_value RUVIA_LIFETIMEBOUND) noexcept {
        const borrowed_bytes borrowed(std::forward<bytes_type>(payload_value));
        return websocket_message(opcode, as_chars(borrowed.view()));
    }

    template <detail::temporary_owning_contiguous_range<std::byte> range_type>
    static websocket_message borrow(websocket_opcode, range_type&&) = delete;

    websocket_message(const websocket_message&) noexcept = default;
    websocket_message& operator=(const websocket_message&) noexcept = default;
    websocket_message(websocket_message&&) noexcept = default;
    websocket_message& operator=(websocket_message&&) noexcept = default;

    [[nodiscard]] constexpr websocket_opcode opcode() const noexcept {
        return opcode_;
    }

    // The payload view borrows the connection read buffer: it is valid only
    // until the next websocket read() on the same connection (the same rule as
    // body_reader::read). Copy the payload before the next read if it must
    // outlive the current message.
    [[nodiscard]] constexpr std::string_view payload() const noexcept {
        return payload_;
    }

    [[nodiscard]] byte_view payload_bytes() const noexcept {
        return as_bytes(payload_);
    }

    [[nodiscard]] bool text() const noexcept {
        return opcode_ == websocket_opcode::text;
    }

    [[nodiscard]] bool binary() const noexcept {
        return opcode_ == websocket_opcode::binary;
    }

private:
    constexpr websocket_message(websocket_opcode opcode, std::string_view payload_value) noexcept :
        opcode_(opcode),
        payload_(payload_value) {}

    websocket_opcode opcode_{websocket_opcode::text};
    std::string_view payload_;
};

class websocket_connection;

enum class websocket_transport_disposition : std::uint8_t { keep_open,
    end_transport };
enum class websocket_frame_submit_status : std::uint8_t {
    accepted,
    not_open,
    invalid_opcode,
    message_too_large,
    invalid_text_payload,
    control_frame_too_large,
    // A fragmented data message is still open; only control frames and frames
    // of its own opcode may be submitted until its final fragment.
    message_in_progress
};
enum class websocket_close_submit_status : std::uint8_t { accepted,
    already_closing,
    closed,
    invalid_code,
    invalid_reason,
    reason_too_large };
enum class websocket_abort_disposition : std::uint8_t { abort_transport,
    no_transport_action };
// Why a WebSocket session ended, as this endpoint observed it; none while it is
// still active. The first cause wins: a later Close, EOF or abort never
// replaces it. The peer Close status itself is the close event's.
enum class websocket_termination : std::uint8_t {
    none,
    // The peer started the close handshake.
    peer_close,
    // The peer answered a locally started close handshake.
    local_close,
    // The transport ended without a Close frame (RFC 6455 section 7.1.5, 1006).
    eof,
    // An invalid frame or message (sent Close 1002).
    protocol_error,
    // A text message or Close reason that is not UTF-8 (sent Close 1007).
    invalid_payload_data,
    // A frame, message or inflated message above the receive limit (sent Close 1009).
    message_too_large,
    // A driver deadline: heartbeat Pong, close handshake or operation timeout.
    timeout,
    // Ended locally: abort(), a local failure or the session's teardown.
    aborted,
    // The transport failed to read or write.
    io_error,
};
enum class websocket_output_consume_status : std::uint8_t { pending,
    drained,
    out_of_range };
enum class websocket_connection_role : std::uint8_t { server,
    client };
using websocket_mask_key_type = std::array<std::byte, 4>;
// Client transports must supply a fresh cryptographically random key per call.
// The context is borrowed and must outlive the connection. Failure is fatal to
// the transport: operations may throw and the caller must abort the connection.
using websocket_mask_key_generator_type = bool (*)(void*, websocket_mask_key_type&) noexcept;

// The pending transport output: bytes() followed by borrowed_bytes(), written in
// that order. borrowed_bytes() is a payload the driver submitted by reference
// (websocket_connection::submit_frame with a websocket_borrowed_payload); it is
// empty otherwise.
class websocket_output_plan final {
public:
    [[nodiscard]] constexpr std::string_view bytes() const noexcept {
        return bytes_;
    }
    [[nodiscard]] byte_view frame_bytes() const noexcept {
        return as_bytes(bytes_);
    }
    [[nodiscard]] constexpr std::string_view borrowed_bytes() const noexcept {
        return borrowed_bytes_;
    }
    [[nodiscard]] byte_view borrowed_payload_bytes() const noexcept {
        return as_bytes(borrowed_bytes_);
    }
    // Total pending bytes: what consume_output() takes once both are written.
    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return bytes_.size() + borrowed_bytes_.size();
    }
    [[nodiscard]] constexpr websocket_transport_disposition disposition() const noexcept {
        return disposition_;
    }

private:
    friend class websocket_connection;
    constexpr websocket_output_plan(std::string_view bytes_value, std::string_view borrowed_bytes_value, websocket_transport_disposition disposition) noexcept :
        bytes_(bytes_value),
        borrowed_bytes_(borrowed_bytes_value),
        disposition_(disposition) {}
    std::string_view bytes_;
    std::string_view borrowed_bytes_;
    websocket_transport_disposition disposition_;
};

class websocket_ping_event final {
public:
    [[nodiscard]] constexpr std::string_view payload() const noexcept {
        return payload_;
    }
    [[nodiscard]] byte_view payload_bytes() const noexcept {
        return as_bytes(payload_);
    }

private:
    friend class websocket_event;
    explicit constexpr websocket_ping_event(std::string_view payload_value) noexcept :
        payload_(payload_value) {}
    std::string_view payload_;
};

class websocket_pong_event final {
public:
    [[nodiscard]] constexpr std::string_view payload() const noexcept {
        return payload_;
    }
    [[nodiscard]] byte_view payload_bytes() const noexcept {
        return as_bytes(payload_);
    }

private:
    friend class websocket_event;
    explicit constexpr websocket_pong_event(std::string_view payload_value) noexcept :
        payload_(payload_value) {}
    std::string_view payload_;
};

class websocket_close_event final {
public:
    // RFC 6455 section 7.1.5 uses 1005 when the peer supplied no status code;
    // section 7.4.1 reserves it from ever being emitted on wire.
    [[nodiscard]] constexpr std::uint16_t close_code() const noexcept {
        return close_code_;
    }
    [[nodiscard]] constexpr std::string_view reason() const noexcept {
        return reason_;
    }

private:
    friend class websocket_event;
    constexpr websocket_close_event(std::uint16_t close_code, std::string_view reason) noexcept :
        close_code_(close_code),
        reason_(reason) {}
    std::uint16_t close_code_;
    std::string_view reason_;
};

class websocket_protocol_error_event final {
public:
    [[nodiscard]] constexpr std::uint16_t close_code() const noexcept {
        return close_code_;
    }

private:
    friend class websocket_event;
    explicit constexpr websocket_protocol_error_event(std::uint16_t close_code) noexcept :
        close_code_(close_code) {}
    std::uint16_t close_code_;
};

class websocket_transport_end_event final {
private:
    friend class websocket_event;
    constexpr websocket_transport_end_event() noexcept = default;
};

// One protocol value shared by both public drivers and the sans-I/O core.
// Payload/reason views borrow the driver's input or message assembly storage;
// the next next_event(), feed() or an append to the driver's input buffer may
// invalidate those views.
class websocket_event final {
public:
    websocket_event(const websocket_event&) = default;
    websocket_event(websocket_event&&) noexcept = default;
    websocket_event& operator=(const websocket_event&) = delete;
    websocket_event& operator=(websocket_event&&) = delete;
    [[nodiscard]] const websocket_message* message() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<websocket_message>(&value_);
    }
    const websocket_message* message() const&& = delete;
    [[nodiscard]] const websocket_ping_event* ping() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<websocket_ping_event>(&value_);
    }
    const websocket_ping_event* ping() const&& = delete;
    [[nodiscard]] const websocket_pong_event* pong() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<websocket_pong_event>(&value_);
    }
    const websocket_pong_event* pong() const&& = delete;
    [[nodiscard]] const websocket_close_event* close() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<websocket_close_event>(&value_);
    }
    const websocket_close_event* close() const&& = delete;
    [[nodiscard]] const websocket_protocol_error_event* protocol_error() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<websocket_protocol_error_event>(&value_);
    }
    const websocket_protocol_error_event* protocol_error() const&& = delete;
    [[nodiscard]] const websocket_transport_end_event* transport_end() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<websocket_transport_end_event>(&value_);
    }
    const websocket_transport_end_event* transport_end() const&& = delete;

private:
    friend class websocket_connection;
    using value_type = std::variant<websocket_message, websocket_ping_event, websocket_pong_event, websocket_close_event, websocket_protocol_error_event, websocket_transport_end_event>;
    template <typename event_type>
    explicit websocket_event(event_type event) noexcept :
        value_(std::move(event)) {}
    [[nodiscard]] static websocket_event message(websocket_opcode opcode, std::string_view payload_value) noexcept {
        return websocket_event(websocket_message::borrow(opcode, payload_value));
    }
    [[nodiscard]] static websocket_event ping(std::string_view payload_value) noexcept {
        return websocket_event(websocket_ping_event(payload_value));
    }
    [[nodiscard]] static websocket_event pong(std::string_view payload_value) noexcept {
        return websocket_event(websocket_pong_event(payload_value));
    }
    [[nodiscard]] static websocket_event close(std::uint16_t code, std::string_view reason) noexcept {
        return websocket_event(websocket_close_event(code, reason));
    }
    [[nodiscard]] static websocket_event protocol_error(std::uint16_t code) noexcept {
        return websocket_event(websocket_protocol_error_event(code));
    }
    [[nodiscard]] static websocket_event make_transport_end() noexcept {
        return websocket_event(websocket_transport_end_event());
    }
    value_type value_;
};

namespace detail {
class zlib_deflate_stream;
class zlib_inflate_stream;
class websocket_deflate;
}  // namespace detail

enum class websocket_inflate_status : std::uint8_t {
    ok,
    error,
    too_large,
};

// RFC 7692 permessage-deflate codecs for directions negotiated without context
// takeover. Such a direction starts every message from an empty dictionary,
// so one owner (for example a worker) can serve any number of connections
// with one codec set instead of a dictionary pair per connection.
//
// Each call handles one whole message and resets the codec it used before
// returning; a codec left by an exception is discarded and recreated by the
// next use: no message, and no failed message, ever influences another. Raw
// deflaters are created on first use for each (compression level, window
// bits) pair; one raw inflater with a 15-bit window serves every receive
// window. Not thread-safe; the address is stable for the borrowers.
class websocket_deflate_codecs final {
public:
    websocket_deflate_codecs() noexcept;
    ~websocket_deflate_codecs();
    websocket_deflate_codecs(const websocket_deflate_codecs&) = delete;
    websocket_deflate_codecs& operator=(const websocket_deflate_codecs&) = delete;
    websocket_deflate_codecs(websocket_deflate_codecs&&) = delete;
    websocket_deflate_codecs& operator=(websocket_deflate_codecs&&) = delete;

    // Appends the compressed message payload to `out` without the trailing
    // 0x00 0x00 0xFF 0xFF of the final flush (RFC 7692 section 7.2.1). The
    // level is 0 through 9 and the negotiated window 8 through 15; anything
    // else throws std::invalid_argument. false reports a codec failure;
    // allocation exceptions propagate with their original type.
    [[nodiscard]] bool deflate_message(std::string_view payload, std::string& out, int compression_level, int window_bits);

    // Appends the decompressed message to `out`, bounded by `message_limit`
    // across everything this call appends (RFC 7692 section 7.2.2).
    [[nodiscard]] websocket_inflate_status inflate_message(std::string_view payload, std::string& out, protocol_byte_limit message_limit);

private:
    // A connection inflates through the shared inflater under its receive
    // storage budget.
    friend class detail::websocket_deflate;
    static constexpr int min_window_bits = 8;
    static constexpr int max_window_bits = 15;
    static constexpr int compression_levels = 10;

    std::array<std::unique_ptr<detail::zlib_deflate_stream>, static_cast<std::size_t>((max_window_bits - min_window_bits + 1) * compression_levels)> deflaters_{};
    std::unique_ptr<detail::zlib_inflate_stream> inflater_;
};

enum class websocket_feed_status : std::uint8_t { accepted,
    inactive,
    backpressured };

struct websocket_frame_options final {
    // False sends a non-final fragment of a text or binary message.
    bool final_{true};
    // Selects permessage-deflate, when negotiated, for a message's first frame.
    bool compress_{true};
};

// A frame payload websocket_connection::submit_frame() queues by reference
// instead of copying. Construction rejects temporary owning containers, whose
// bytes would expire before the transport writes them.
class websocket_borrowed_payload final {
public:
    explicit constexpr websocket_borrowed_payload(borrowed_text bytes RUVIA_LIFETIMEBOUND) noexcept :
        bytes_(bytes.view()) {}

    template <typename bytes_type>
        requires(!std::convertible_to<bytes_type&&, borrowed_text> && std::convertible_to<bytes_type&&, borrowed_bytes>)
    explicit websocket_borrowed_payload(bytes_type&& bytes RUVIA_LIFETIMEBOUND) noexcept :
        bytes_(as_chars(borrowed_bytes(std::forward<bytes_type>(bytes)).view())) {}

    template <detail::temporary_owning_contiguous_range<std::byte> range_type>
    explicit websocket_borrowed_payload(range_type&&) = delete;

    [[nodiscard]] constexpr std::string_view bytes() const noexcept {
        return bytes_.view();
    }

    [[nodiscard]] byte_view raw_bytes() const noexcept {
        return as_bytes(bytes_.view());
    }

private:
    borrowed_text bytes_;
};

// Charges the receive storage a connection holds beyond its input buffer --
// the reassembly of a fragmented message and permessage-deflate output, each
// up to the receive message limit -- so that its owner bounds them together
// with its other inbound memory. resize_ receives the total bytes of that
// storage: before it grows (the growth is refused when it returns false), and
// after it grew or released memory (false after a growth discards the grown
// storage). A refused growth fails the message as too large (Close 1009). The
// callback must not throw and is called only inside next_event().
struct websocket_receive_storage_budget final {
    bool (*resize_)(void* context, std::size_t bytes) noexcept {nullptr};
    void* context_{nullptr};
};

struct websocket_connection_options final {
    protocol_byte_limit message_limit_{protocol_byte_limit::limited(default_max_websocket_message_bytes)};
    // Additional receive-only ceiling, including message aggregation and inflation.
    // The smaller of this limit and message_limit_ applies to input; output is unchanged.
    protocol_byte_limit receive_message_limit_{};
    websocket_compression compression_{(websocket_compression{})};
    websocket_connection_role role_{websocket_connection_role::server};
    websocket_mask_key_generator_type mask_key_generator_{nullptr};
    void* mask_key_context_{nullptr};
    // The private deflater of a direction negotiated with context takeover.
    websocket_zlib_options deflater_{};
    // Borrowed codecs for every permessage-deflate direction negotiated without
    // context takeover; they must outlive the connection and are used only
    // synchronously inside its calls. nullptr gives such a direction a private
    // codec too. Private codecs are created on the direction's first
    // compressed message.
    websocket_deflate_codecs* shared_deflate_{nullptr};
    // Independent bound for feed() bytes awaiting next_event(). A rejected feed
    // consumes nothing; drain events or provide smaller chunks before retrying.
    std::size_t max_buffered_input_bytes_{default_max_websocket_message_bytes + 14};
    // Unset leaves the receive storage uncharged.
    websocket_receive_storage_budget receive_storage_{};
};

// Sans-I/O RFC 6455 driver for an already upgraded connection. Input arrives
// through feed(), into a buffer the connection owns unless it was constructed
// with the caller's input buffer; with a borrowed buffer the caller may also
// append received bytes directly before calling next_event(). A borrowed
// buffer must outlive the
// connection. The role fixes inbound mask validation and outbound masking,
// including automatic Pong/Close. After the close handshake a server plans
// end_transport once its output is flushed; a client keeps the transport open
// (liveness awaiting_peer_eof, which feed() and next_event() answer by
// discarding input) until notify_transport_eof(), because the server closes
// first (RFC 6455 section 7.1.1). Event views remain valid until the next
// feed(), next_event() or an append to a borrowed input buffer. Output bytes
// remain valid until next_event(), submit_frame(), submit_close(),
// consume_output(), or destruction. Input, EOF and abort do not invalidate an
// in-flight write.
class websocket_connection final {
public:
    explicit websocket_connection(websocket_connection_options options = {});
    explicit websocket_connection(http_io_buffer& input, websocket_connection_options options = {});
    ~websocket_connection();
    websocket_connection(const websocket_connection&) = delete;
    websocket_connection& operator=(const websocket_connection&) = delete;
    websocket_connection(websocket_connection&&) noexcept;
    websocket_connection& operator=(websocket_connection&&) noexcept;

    // Input may borrow the previous event payload; any required snapshot is
    // taken before reclaiming consumed input storage.
    [[nodiscard]] websocket_feed_status feed(std::string_view input) &;
    websocket_feed_status feed(std::string_view) && = delete;
    template <typename bytes_type>
        requires(!std::convertible_to<bytes_type&&, std::string_view> && std::convertible_to<bytes_type&&, byte_view>)
    [[nodiscard]] websocket_feed_status feed(bytes_type&& input) & {
        return feed(as_chars(byte_view(std::forward<bytes_type>(input))));
    }
    template <typename bytes_type>
        requires(!std::convertible_to<bytes_type&&, std::string_view> && std::convertible_to<bytes_type&&, byte_view>)
    websocket_feed_status feed(bytes_type&&) && = delete;
    [[nodiscard]] std::optional<websocket_event> next_event() & RUVIA_LIFETIMEBOUND;
    std::optional<websocket_event> next_event() && = delete;
    [[nodiscard]] std::size_t needed_input_bytes() const noexcept;
    [[nodiscard]] websocket_output_plan output_plan() const& noexcept RUVIA_LIFETIMEBOUND;
    websocket_output_plan output_plan() const&& = delete;
    [[nodiscard]] websocket_output_consume_status consume_output(std::size_t bytes) noexcept;
    void commit_transport_end() noexcept;
    // Stops accepting input and discards unsent output. When buffered input
    // has not been polled, next_event() processes it before signaling
    // transport end. Records eof unless an earlier cause, such as a
    // buffered peer Close, was observed.
    void notify_transport_eof() noexcept;
    // `cause` tells why the driver aborts (none records aborted); an earlier
    // termination cause is kept.
    [[nodiscard]] websocket_abort_disposition abort(websocket_termination cause = websocket_termination::aborted) noexcept;
    [[nodiscard]] websocket_liveness_mode liveness_mode() const noexcept;
    [[nodiscard]] websocket_termination termination() const noexcept;
    // Input of a message is outstanding: a fragmented message is open, or
    // bytes of a frame next_event() has not returned are buffered. Drivers time
    // message completion with it.
    [[nodiscard]] bool message_pending() const noexcept;
    // RFC 6455 wire bytes of whole frames: header, mask key and payload as
    // framed, so after permessage-deflate, data and control frames alike.
    // Received counts every frame next_event() parsed; sent counts the output
    // consume_output() acknowledged. Both saturate.
    [[nodiscard]] std::uint64_t bytes_received() const noexcept;
    [[nodiscard]] std::uint64_t bytes_sent() const noexcept;
    // One frame of a text or binary message, or a Ping or Pong. A data frame is
    // a fragment of its message (RFC 6455 section 5.4): a final frame that
    // continues no open message is a whole message; with final_ false the
    // first frame opens the message with `opcode`, and with RSV1 when
    // compress_ selects permessage-deflate; later frames of the same opcode
    // are its continuation frames, and the final one ends it. Ping, Pong and
    // Close may be submitted between fragments; a data frame of the other
    // opcode reports message_in_progress until the final fragment, and a
    // non-final control frame reports invalid_opcode (section 5.5). A whole
    // message stays uncompressed when deflate does not shrink it; a
    // fragmented compressed message continues one DEFLATE stream across its
    // fragments, each ending at a sync flush (RFC 7692 section 7.2.1), and its
    // first frame fixes compression for all of them. Text is validated across
    // fragment boundaries and the message limit covers the whole message. A
    // rejected frame leaves an open message open. A failed submission
    // preserves queued output and discards any unsent compression history. It
    // can be retried unless resetting the codec also failed, in which case
    // liveness_mode() reports inactive.
    // This form copies the payload into the connection's output before returning.
    [[nodiscard]] websocket_frame_submit_status submit_frame(websocket_opcode opcode, std::string_view payload, websocket_frame_options options = {});
    template <typename bytes_type>
        requires(!std::convertible_to<bytes_type&&, std::string_view> && std::convertible_to<bytes_type&&, byte_view>)
    [[nodiscard]] websocket_frame_submit_status submit_frame(websocket_opcode opcode, bytes_type&& payload, websocket_frame_options options = {}) {
        return submit_frame(opcode, as_chars(byte_view(std::forward<bytes_type>(payload))), options);
    }
    // The same submission queuing an uncompressed, unmasked payload by
    // reference: output_plan() exposes it as borrowed_bytes() after the frame
    // header. Its bytes must stay alive and unchanged until consume_output()
    // has acknowledged them, abort(), or destruction. A masked (client) or
    // compressed frame, or a payload overlapping the pending output, is copied.
    [[nodiscard]] websocket_frame_submit_status submit_frame(websocket_opcode opcode, websocket_borrowed_payload payload, websocket_frame_options options = {});
    [[nodiscard]] websocket_close_submit_status submit_close(websocket_close_code code, std::string_view reason);

private:
    class impl_type;
    std::unique_ptr<impl_type> impl_;
};

}  // namespace ruvia
