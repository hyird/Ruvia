#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "ruvia/borrowed_text.h"
#include "ruvia/decode_step.h"
#include "ruvia/http_protocol.h"

namespace ruvia {
struct sse_message final {
    // SSE messages may be retained before they are formatted. Keep their text
    // zero-copy while preventing a temporary owning string from leaving an
    // already-dangling view in the saved message.
    // Absence emits no data field, so an event/id/retry-only block does not
    // dispatch a MessageEvent. A present empty value emits `data:` and therefore
    // dispatches one event whose data is empty.
    // CR, LF and CRLF in data separate lines; a final empty line is preserved.
    std::optional<::ruvia::borrowed_text> data_{};
    ::ruvia::borrowed_text event_{};
    std::optional<::ruvia::borrowed_text> id_{};
    std::optional<std::chrono::milliseconds> retry_{};
};

// Build one complete UTF-8 event-stream block. Invalid event/id line syntax
// or a field that is not well-formed UTF-8 throws std::invalid_argument.
// append_sse_message() appends into reusable storage, preserving existing bytes
// on failure and allowing message views to alias output.
void append_sse_message(std::string& output, const sse_message& message);
[[nodiscard]] std::string format_sse_message(const sse_message& message);

// Build one complete UTF-8 SSE comment block (": <line>\n...\n", e.g. keepalive).
// CR, LF and CRLF split lines into separate comment lines. Invalid UTF-8 throws
// std::invalid_argument. Preserves existing bytes on failure and allows aliasing.
void append_sse_comment(std::string& output, borrowed_text comment);
[[nodiscard]] std::string format_sse_comment(borrowed_text comment);

struct sse_parser_options final {
    // Bytes buffered for the event being assembled: its data lines with their
    // LFs, its current event type, and a pending id field value. Comments and
    // ignored fields buffer nothing. UTF-8 replacement bytes count toward the
    // same limit. Exceeding it fails the stream.
    protocol_byte_limit event_limit_{protocol_byte_limit::limited(default_max_sse_event_bytes)};
};

// Why parse() failed the stream.
enum class sse_parse_error : std::uint8_t {
    // An event exceeded sse_parser_options::event_limit_.
    event_limit_exceeded,
};

// One dispatched event (WHATWG HTML, "Dispatch the event"). Its views borrow
// the parser and remain valid until the parser's next parse(), finish_input(),
// reset(), move or destruction. Every view is well-formed UTF-8.
class sse_event final {
public:
    // The event type; "message" when the event named none.
    [[nodiscard]] constexpr std::string_view type() const noexcept {
        return type_;
    }
    // The data lines joined by LF.
    [[nodiscard]] constexpr std::string_view data() const noexcept {
        return data_;
    }
    [[nodiscard]] constexpr std::string_view last_event_id() const noexcept {
        return last_event_id_;
    }

private:
    friend class sse_parser;

    constexpr sse_event(std::string_view type, std::string_view data, std::string_view last_event_id) noexcept :
        type_(type),
        data_(data),
        last_event_id_(last_event_id) {}

    std::string_view type_;
    std::string_view data_;
    std::string_view last_event_id_;
};

using sse_parse_failure = decode_failure<sse_parse_error>;

// One parse() outcome. consumed_bytes() counts the input the parser took:
// through the blank line that completed the event (including both CRLF bytes
// if available; a split LF is consumed with the next chunk),
// up to the field bytes that failed the stream, or all of it when more input
// is needed.
using sse_parse_result = decode_step<decode_need_input, sse_event, sse_parse_failure>;

// Sans-I/O text/event-stream parser (WHATWG HTML, "Parsing an event stream")
// for one response body, fed in chunks of any size. It skips one leading
// UTF-8 BOM, ends lines at CRLF, LF or CR (a CRLF split across chunks
// included), replaces ill-formed UTF-8 with U+FFFD in event values, and
// handles the event, data, id and retry fields; comments and other fields are
// ignored. Each input byte is scanned once: an incomplete line keeps only its
// field's routed value, never the raw line. The end of the stream discards an
// incomplete line or event. finish_input() ends the stream (finished); a failure
// leaves the parser failed. Only reset() leaves the finished or failed state;
// it starts a new stream and keeps buffer capacity within a small bound.
class sse_parser final {
public:
    explicit sse_parser(sse_parser_options options = {}) noexcept;
    sse_parser(const sse_parser&) = delete;
    sse_parser& operator=(const sse_parser&) = delete;
    // Transfers stream progress and resets the source for a new stream.
    sse_parser(sse_parser&& other) noexcept;
    sse_parser& operator=(sse_parser&&) = delete;
    ~sse_parser() = default;

    // Consumes input until the next event is complete, the stream fails, or
    // the input ends. Call it again with the unconsumed suffix. A parser that
    // is not active throws std::logic_error.
    // If processing throws, the parser becomes failed and discards the
    // incomplete event before propagating the exception.
    [[nodiscard]] sse_parse_result parse(std::string_view input) & RUVIA_LIFETIMEBOUND;
    sse_parse_result parse(std::string_view input) && = delete;
    // End of the stream: an active parser discards any incomplete event and
    // becomes finished. No effect otherwise.
    void finish_input() noexcept;
    void reset() noexcept;

    [[nodiscard]] codec_state state() const noexcept {
        return state_;
    }
    // The stream's last event ID string, set by each blank line from the id
    // fields received so far; the value of a reconnection's Last-Event-ID.
    [[nodiscard]] std::string_view last_event_id() const& noexcept RUVIA_LIFETIMEBOUND {
        return last_event_id_;
    }
    std::string_view last_event_id() const&& = delete;
    // The latest valid retry field; absent until one arrives.
    [[nodiscard]] std::optional<std::chrono::milliseconds> reconnection_time() const noexcept {
        return reconnection_time_;
    }

private:
    enum class field_kind : std::uint8_t {
        name,
        ignored,
        retry,
        data,
        event,
        id,
    };

    enum class data_phase : std::uint8_t {
        collecting,
        // The last data line's LF is charged but not yet a separator.
        pending_lf,
        // The returned event still borrows data_ and event_type_.
        published,
    };

    [[nodiscard]] std::size_t remaining_event_bytes() const noexcept;
    [[nodiscard]] std::string& field_value() noexcept;
    void begin_field(std::string_view name);
    [[nodiscard]] std::size_t consume_retry(std::string_view bytes) noexcept;
    [[nodiscard]] bool end_line();
    void reset_line() noexcept;
    void release_event_buffers() noexcept;
    void discard_pending(codec_state next) noexcept;

    std::string data_;
    std::string event_type_;
    // An id value cannot replace its predecessor until the line is NUL-free.
    std::string value_;
    // Published only at a blank line; an empty ID is a valid pending update.
    std::string last_event_id_buffer_;
    std::string last_event_id_;
    std::optional<std::chrono::milliseconds> reconnection_time_{};
    std::size_t event_limit_;
    // Earlier chunks of this field are ASCII and need no UTF-8 repair.
    std::size_t utf8_start_{std::string::npos};
    std::uint64_t retry_value_{0};
    // Only names split across chunks need storage.
    std::array<char, 5> name_{};
    std::uint8_t name_size_{0};
    bool retry_digits_{false};
    bool event_id_pending_{false};
    data_phase data_phase_{data_phase::collecting};
    // An optional space after ':' or LF after CR straddles the chunk boundary.
    char optional_byte_{};
    // Leading BOM bytes matched so far while the stream start is unsettled.
    std::uint8_t bom_matched_{0};
    bool bom_settled_{false};
    field_kind field_{field_kind::name};
    codec_state state_{codec_state::active};
};
}  // namespace ruvia
