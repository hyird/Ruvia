#pragma once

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
#include "ruvia/websocket_frame.h"

namespace ruvia {

inline constexpr std::size_t websocket_idle_read_bytes = 512;

enum class websocket_liveness_mode : std::uint8_t { open,
    awaiting_peer_close,
    awaiting_peer_eof,
    inactive };

// RFC 7692 permessage-deflate negotiation parameters (omitted window implies 15).
struct websocket_compression final {
    bool enabled_{false};
    bool server_no_context_takeover_{true};
    bool client_no_context_takeover_{true};
    std::optional<int> server_max_window_bits_{};
    std::optional<int> client_max_window_bits_{};
    bool operator==(const websocket_compression&) const = default;
};

// zlib deflater parameters: level 0-9, mem_level 1-9.
struct websocket_zlib_options final {
    int compression_level_{6};
    int mem_level_{8};
};

// Throws std::invalid_argument outside zlib's valid ranges.
inline void validate_websocket_zlib_options(websocket_zlib_options config) {
    if (config.compression_level_ < 0 || config.compression_level_ > 9) {
        throw std::invalid_argument("WebSocket compression level must be between 0 and 9");
    }
    if (config.mem_level_ < 1 || config.mem_level_ > 9) {
        throw std::invalid_argument("WebSocket deflate memory level must be between 1 and 9");
    }
}

struct websocket_server_deflate_options final {
    bool enabled_{true};
    bool context_takeover_{false};
    websocket_zlib_options deflater_{};
};

struct websocket_client_deflate_offer final {
    websocket_compression compression_{};
    bool offer_client_max_window_bits_{true};
    websocket_zlib_options deflater_{};
};

class websocket_message final {
public:
    // Zero-copy view over caller-owned payload storage; rejects owning temporaries.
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

    // Borrows connection read storage until the next read/poll on that connection.
    [[nodiscard]] constexpr std::string_view text() const noexcept {
        return payload_;
    }

    [[nodiscard]] byte_view bytes() const noexcept {
        return as_bytes(payload_);
    }

    [[nodiscard]] constexpr bool is_text() const noexcept {
        return opcode_ == websocket_opcode::text;
    }

    [[nodiscard]] constexpr bool is_binary() const noexcept {
        return opcode_ == websocket_opcode::binary;
    }

private:
    constexpr websocket_message(websocket_opcode opcode, std::string_view payload_value) noexcept :
        opcode_(opcode),
        payload_(payload_value) {}

    websocket_opcode opcode_{websocket_opcode::text};
    std::string_view payload_;
};

class websocket_protocol;

enum class websocket_transport_disposition : std::uint8_t { keep_open,
    end_transport };
enum class websocket_frame_submit_status : std::uint8_t {
    accepted,
    not_open,
    invalid_opcode,
    message_too_large,
    invalid_text_payload,
    control_frame_too_large,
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
// First observed session termination cause (none while active).
enum class websocket_termination : std::uint8_t {
    none,
    peer_close,
    local_close,
    eof,
    protocol_error,
    invalid_payload_data,
    message_too_large,
    timeout,
    aborted,
    io_error,
};
enum class websocket_output_consume_status : std::uint8_t { pending,
    drained,
    out_of_range };
enum class websocket_protocol_role : std::uint8_t { server,
    client };

// Pending wire output: write frame_bytes() then borrowed_payload_bytes().
class websocket_output_plan final {
public:
    [[nodiscard]] byte_view frame_bytes() const noexcept {
        return as_bytes(bytes_);
    }
    [[nodiscard]] constexpr std::string_view frame_text() const noexcept {
        return bytes_;
    }
    [[nodiscard]] byte_view borrowed_payload_bytes() const noexcept {
        return as_bytes(borrowed_bytes_);
    }
    [[nodiscard]] constexpr std::string_view borrowed_payload_text() const noexcept {
        return borrowed_bytes_;
    }
    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return bytes_.size() + borrowed_bytes_.size();
    }
    [[nodiscard]] constexpr websocket_transport_disposition disposition() const noexcept {
        return disposition_;
    }

private:
    friend class websocket_protocol;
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
    [[nodiscard]] constexpr std::string_view text() const noexcept {
        return payload_;
    }
    [[nodiscard]] byte_view bytes() const noexcept {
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
    [[nodiscard]] constexpr std::string_view text() const noexcept {
        return payload_;
    }
    [[nodiscard]] byte_view bytes() const noexcept {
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
    [[nodiscard]] constexpr std::optional<websocket_close_code> close_code() const noexcept {
        return close_code_;
    }
    [[nodiscard]] constexpr std::string_view reason() const noexcept {
        return reason_;
    }

private:
    friend class websocket_event;
    constexpr websocket_close_event(std::optional<websocket_close_code> close_code, std::string_view reason) noexcept :
        close_code_(close_code),
        reason_(reason) {}
    std::optional<websocket_close_code> close_code_;
    std::string_view reason_;
};

class websocket_protocol_error_event final {
public:
    [[nodiscard]] constexpr websocket_close_code close_code() const noexcept {
        return close_code_;
    }

private:
    friend class websocket_event;
    explicit constexpr websocket_protocol_error_event(websocket_close_code close_code) noexcept :
        close_code_(close_code) {}
    websocket_close_code close_code_;
};

class websocket_transport_end_event final {
private:
    friend class websocket_event;
    constexpr websocket_transport_end_event() noexcept = default;
};

// Views borrow driver input/reassembly storage until the next feed()/next_event().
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
    friend class websocket_protocol;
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
    [[nodiscard]] static websocket_event close(std::optional<websocket_close_code> code, std::string_view reason) noexcept {
        return websocket_event(websocket_close_event(code, reason));
    }
    [[nodiscard]] static websocket_event protocol_error(websocket_close_code code) noexcept {
        return websocket_event(websocket_protocol_error_event(code));
    }
    [[nodiscard]] static websocket_event make_transport_end() noexcept {
        return websocket_event(websocket_transport_end_event());
    }
    value_type value_;
};

namespace detail {
class websocket_deflate;
}  // namespace detail

enum class websocket_inflate_status : std::uint8_t {
    ok,
    error,
    too_large,
};

struct websocket_deflate_message_options final {
    int compression_level_{6};
    int window_bits_{15};
    int mem_level_{8};
};

// Pure single-stream RFC 7692 permessage-deflate encoder (no pooling).
class websocket_deflate_encoder final {
public:
    explicit websocket_deflate_encoder(websocket_deflate_message_options options = {});
    ~websocket_deflate_encoder();
    websocket_deflate_encoder(const websocket_deflate_encoder&) = delete;
    websocket_deflate_encoder& operator=(const websocket_deflate_encoder&) = delete;
    websocket_deflate_encoder(websocket_deflate_encoder&&) noexcept;
    websocket_deflate_encoder& operator=(websocket_deflate_encoder&&) noexcept;

    // Appends compressed payload without trailing 00 00 FF FF and resets for reuse.
    [[nodiscard]] bool deflate_message(std::string_view payload, std::string& out);
    [[nodiscard]] bool reset() noexcept;
    [[nodiscard]] websocket_deflate_message_options options() const noexcept;

private:
    friend class detail::websocket_deflate;
    struct impl_type;
    std::unique_ptr<impl_type> impl_;
};

// Pure single-stream RFC 7692 permessage-deflate decoder (no pooling).
class websocket_deflate_decoder final {
public:
    explicit websocket_deflate_decoder(int window_bits = 15);
    ~websocket_deflate_decoder();
    websocket_deflate_decoder(const websocket_deflate_decoder&) = delete;
    websocket_deflate_decoder& operator=(const websocket_deflate_decoder&) = delete;
    websocket_deflate_decoder(websocket_deflate_decoder&&) noexcept;
    websocket_deflate_decoder& operator=(websocket_deflate_decoder&&) noexcept;

    // Decompresses one message bounded by message_limit and resets for reuse.
    [[nodiscard]] websocket_inflate_status inflate_message(std::string_view payload, std::string& out, protocol_byte_limit message_limit);
    [[nodiscard]] bool reset() noexcept;

private:
    friend class detail::websocket_deflate;
    struct impl_type;
    std::unique_ptr<impl_type> impl_;
};

// Optional external codec provider for no-context-takeover directions.
// The runtime layer may supply a worker-local pool; ruvia-http keeps none.
struct websocket_deflate_codec_provider final {
    std::unique_ptr<websocket_deflate_encoder> (*acquire_encoder_)(void* context, websocket_deflate_message_options options) noexcept {nullptr};
    void (*release_encoder_)(void* context, std::unique_ptr<websocket_deflate_encoder> encoder) noexcept {nullptr};
    std::unique_ptr<websocket_deflate_decoder> (*acquire_decoder_)(void* context) noexcept {nullptr};
    void (*release_decoder_)(void* context, std::unique_ptr<websocket_deflate_decoder> decoder) noexcept {nullptr};
    void* context_{nullptr};
};

enum class websocket_feed_status : std::uint8_t { accepted,
    inactive,
    backpressured };

struct websocket_frame_options final {
    bool final_{true};
    bool compress_{true};
};

// Tracks reassembly and inflate storage. The context must outlive the
// protocol; destruction releases any remaining charge through resize_(..., 0).
struct websocket_receive_storage_budget final {
    bool (*resize_)(void* context, std::size_t bytes) noexcept {nullptr};
    void* context_{nullptr};
};

struct websocket_protocol_options final {
    protocol_byte_limit receive_message_limit_{protocol_byte_limit::limited(default_max_websocket_message_bytes)};
    protocol_byte_limit send_message_limit_{protocol_byte_limit::limited(default_max_websocket_message_bytes)};
    websocket_compression compression_{(websocket_compression{})};
    websocket_protocol_role role_{websocket_protocol_role::server};
    websocket_mask_key_generator mask_key_generator_{nullptr};
    void* mask_key_context_{nullptr};
    websocket_zlib_options deflater_{};
    // Optional shared codec provider for no-context-takeover directions; must outlive protocol.
    websocket_deflate_codec_provider shared_deflate_{};
    std::optional<positive_size> max_buffered_input_bytes_{};
    websocket_receive_storage_budget receive_storage_{};
};

// Sans-I/O RFC 6455 protocol state machine for an upgraded connection.
// A borrowed input buffer must outlive this object. Event views expire on next
// feed()/next_event(); output views expire on mutating calls or destruction.
class websocket_protocol final {
public:
    explicit websocket_protocol(websocket_protocol_options options = {});
    explicit websocket_protocol(http_io_buffer& input RUVIA_LIFETIMEBOUND, websocket_protocol_options options = {});
    ~websocket_protocol();
    websocket_protocol(const websocket_protocol&) = delete;
    websocket_protocol& operator=(const websocket_protocol&) = delete;
    websocket_protocol(websocket_protocol&&) noexcept;
    websocket_protocol& operator=(websocket_protocol&&) noexcept;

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
    void notify_transport_eof() noexcept;
    [[nodiscard]] websocket_abort_disposition abort(websocket_termination cause = websocket_termination::aborted) noexcept;
    [[nodiscard]] websocket_liveness_mode liveness_mode() const noexcept;
    [[nodiscard]] websocket_termination termination() const noexcept;
    [[nodiscard]] bool message_pending() const noexcept;
    [[nodiscard]] std::uint64_t bytes_received() const noexcept;
    [[nodiscard]] std::uint64_t bytes_sent() const noexcept;

    [[nodiscard]] websocket_frame_submit_status submit_frame(websocket_opcode opcode, std::string_view payload, websocket_frame_options options = {});
    template <typename bytes_type>
        requires(!std::convertible_to<bytes_type&&, std::string_view> && std::convertible_to<bytes_type&&, byte_view>)
    [[nodiscard]] websocket_frame_submit_status submit_frame(websocket_opcode opcode, bytes_type&& payload, websocket_frame_options options = {}) {
        return submit_frame(opcode, as_chars(byte_view(std::forward<bytes_type>(payload))), options);
    }
    // Borrows unmasked/uncompressed payload until consume_output(), abort(), or destruction.
    // Views into this protocol's input, event or output buffers are copied.
    [[nodiscard]] websocket_frame_submit_status submit_borrowed_frame(websocket_opcode opcode, borrowed_text payload RUVIA_LIFETIMEBOUND, websocket_frame_options options = {});
    template <typename bytes_type>
        requires(!std::convertible_to<bytes_type&&, borrowed_text> && std::convertible_to<bytes_type&&, borrowed_bytes>)
    [[nodiscard]] websocket_frame_submit_status submit_borrowed_frame(websocket_opcode opcode, bytes_type&& payload RUVIA_LIFETIMEBOUND, websocket_frame_options options = {}) {
        return submit_borrowed_frame(opcode, borrowed_text(as_chars(borrowed_bytes(std::forward<bytes_type>(payload)).view())), options);
    }
    template <detail::temporary_owning_contiguous_range<std::byte> range_type>
    websocket_frame_submit_status submit_borrowed_frame(websocket_opcode, range_type&&, websocket_frame_options = {}) = delete;
    [[nodiscard]] websocket_close_submit_status submit_close(websocket_close_code code, std::string_view reason);

private:
    class impl_type;
    std::unique_ptr<impl_type> impl_;
};

}  // namespace ruvia
