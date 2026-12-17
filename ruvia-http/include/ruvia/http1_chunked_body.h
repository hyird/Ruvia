#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decode_step.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_status.h"

namespace ruvia {

inline constexpr std::string_view http1_chunk_data_terminator = "\r\n";
inline constexpr std::string_view http1_last_chunk_prefix = "0\r\n";
inline constexpr std::string_view http1_trailer_section_terminator = "\r\n";

// The HTTP/1 chunk-size line, including its terminating CRLF. The caller owns
// framing decisions; this value only formats one chunk's wire prefix.
class http1_chunk_header final {
public:
    explicit constexpr http1_chunk_header(std::size_t chunk_size) noexcept {
        auto* cursor_value = storage_.data() + storage_.size();
        *--cursor_value = '\n';
        *--cursor_value = '\r';
        do {
            *--cursor_value = lower_hex_digit(static_cast<int>(chunk_size & 0x0fU));
            chunk_size >>= 4U;
        } while (chunk_size != 0);
        offset_ = static_cast<std::size_t>(cursor_value - storage_.data());
    }

    [[nodiscard]] constexpr std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::string_view(storage_.data() + offset_, storage_.size() - offset_);
    }
    [[nodiscard]] std::string_view view() const&& = delete;

private:
    std::array<char, sizeof(std::size_t) * 2 + 2> storage_{};
    std::size_t offset_;
};

enum class http1_chunk_decode_error : std::uint8_t {
    invalid_framing,
    body_limit_exceeded,
    framing_limit_exceeded,
};

// The end of a chunked body, zero-size chunk and trailer section included.
class http1_chunk_decode_complete final {
public:
    // The received trailer section, empty when there was none. The fields
    // borrow the decoder that produced this result (see
    // http1_chunked_body_decoder).
    [[nodiscard]] constexpr const http_header_block& trailers() const noexcept {
        return trailers_;
    }

private:
    friend class http1_chunked_body_decoder;
    explicit constexpr http1_chunk_decode_complete(const http_header_block& trailers RUVIA_LIFETIMEBOUND) noexcept :
        trailers_(trailers) {}
    const http_header_block& trailers_;
};

using http1_chunk_decode_failure = decode_failure<http1_chunk_decode_error>;

// One decode() outcome: more input needed, chunk payload bytes borrowed from
// the input, the end of the body, or a framing failure.
using http1_chunk_decode_result = decode_step<decode_need_input, decode_output, http1_chunk_decode_complete, http1_chunk_decode_failure>;

// How a received trailer section treats obs-fold (RFC 9112 section 5.2). A
// server may reject a request carrying it (the default); a user agent must
// replace each obs-fold in a response with SP before interpreting the value,
// so a response decoder accepts it. An accepted fold is validated, against the
// field syntax and the section budget, and published as its HTTP unfolding:
// the obs-fold and adjacent OWS become one SP.
enum class http1_trailer_obs_fold : std::uint8_t {
    reject,
    accept,
};

// The message whose trailer section a decoder receives. A received field its
// sender was not permitted to generate as a trailer of that message (RFC 9110
// section 6.5.1) is not a framing error; it is discarded rather than published
// (RFC 9112 section 7.1.2).
enum class http1_trailer_message : std::uint8_t {
    request,
    response,
};

struct http1_chunked_body_decoder_options final {
    protocol_byte_limit body_limit_{protocol_byte_limit::unlimited()};
    http1_trailer_obs_fold obs_fold_{http1_trailer_obs_fold::reject};
    http1_trailer_message trailer_message_{http1_trailer_message::request};
};

namespace detail {

// Shared HTTP/1 chunk framing state machine used by both
// http1_chunked_body_decoder and http1_chunk_cursor.
class http1_chunk_framing_core final {
public:
    using pull_step = std::variant<decode_need_input, decode_output, const http_header_block*, http1_chunk_decode_error>;

    explicit http1_chunk_framing_core(http1_chunked_body_decoder_options config = {}) noexcept :
        body_limit_(config.body_limit_),
        obs_fold_(config.obs_fold_),
        trailer_message_(config.trailer_message_) {}
    ~http1_chunk_framing_core();
    http1_chunk_framing_core(const http1_chunk_framing_core&) = delete;
    http1_chunk_framing_core& operator=(const http1_chunk_framing_core&) = delete;
    http1_chunk_framing_core(http1_chunk_framing_core&&) noexcept;
    http1_chunk_framing_core& operator=(http1_chunk_framing_core&&) noexcept;

    [[nodiscard]] pull_step pull(std::string_view available RUVIA_LIFETIMEBOUND, std::size_t& cursor) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::optional<http1_chunk_decode_error> commit_payload(std::string_view available, std::size_t& cursor, std::size_t consumed_payload_bytes) noexcept;
    [[nodiscard]] codec_state state() const noexcept;
    [[nodiscard]] bool has_remaining_payload() const noexcept {
        return remaining_ != 0;
    }
    [[nodiscard]] http_header_block extract_trailers() & noexcept;
    void retire_trailers() noexcept;
    void reset() noexcept;

private:
    enum class progress : std::uint8_t {
        size_line,
        body,
        delimiter,
        trailers,
        complete,
    };

    protocol_byte_limit body_limit_;
    http1_trailer_obs_fold obs_fold_;
    // A failed decoder keeps reporting its error without consuming input.
    std::variant<progress, http1_chunk_decode_error> state_{progress::size_line};
    // Bytes of the pending size line or trailer section already scanned for LF.
    std::size_t size_line_search_offset_{0};
    std::size_t trailer_search_offset_{0};
    std::size_t remaining_{0};
    std::size_t decoded_bytes_{0};
    // Charged size-line bytes beyond the shortest hex size; never exceeds
    // max_http_header_bytes.
    std::size_t framing_overhead_bytes_{0};
    http1_trailer_message trailer_message_;
    http_header_block trailers_;
};

}  // namespace detail

// Incremental sans-I/O HTTP/1 chunk framing decoder. Payload views borrow the
// supplied input and remain valid only until it is modified;
// incomplete framing stays unconsumed for the caller to retain. The body limit
// counts chunk payload bytes, which may still be transfer-encoded.
// RFC 9112 places no limit on the chunk count, and a zero-size chunk ends the
// body, so empty chunks cannot repeat. Each chunk-size line (including
// extensions) and the encoded trailer section (including its final empty line)
// are bounded independently by max_http_header_bytes. Searches stop at those
// caps, and reaching a cap with no terminator reports framing_limit_exceeded
// without inspecting later bytes. Size-line bytes beyond the shortest hex size
// (leading zeros and chunk-ext) also share one per-message budget of
// max_http_header_bytes (RFC 9112 section 7.1.1); exceeding it reports
// framing_limit_exceeded. Malformed framing within the permitted prefix still
// reports invalid_framing.
// Trailer sections must also fit http_trailer_section_budget(): the field
// count and normalized byte limits both report framing_limit_exceeded.
// obs-fold follows http1_chunked_body_decoder_options::obs_fold_; fields the
// sender was not permitted to generate follow trailer_message_.
// The complete alternative publishes the remaining fields in received order,
// names lowercase and values without surrounding OWS. The decoder owns them:
// storage is allocated only for a section that keeps a field, and the view
// stays valid until extract_trailers(), the next decode() or reset() call, or
// until the decoder is moved from, assigned to or destroyed.
// If storing trailers throws, retry decode() with the same input.
// A finished or failed decoder consumes no further input: decode() repeats
// the terminal result (a finished one without its trailers) until reset().
class http1_chunked_body_decoder final {
public:
    explicit http1_chunked_body_decoder(http1_chunked_body_decoder_options config = {}) noexcept;
    ~http1_chunked_body_decoder();
    http1_chunked_body_decoder(const http1_chunked_body_decoder&) = delete;
    http1_chunked_body_decoder& operator=(const http1_chunked_body_decoder&) = delete;
    http1_chunked_body_decoder(http1_chunked_body_decoder&&) noexcept;
    http1_chunked_body_decoder& operator=(http1_chunked_body_decoder&&) noexcept;

    // At most max_body_bytes of chunk payload are published per call.
    [[nodiscard]] http1_chunk_decode_result decode(std::string_view available RUVIA_LIFETIMEBOUND, std::size_t max_body_bytes = (std::numeric_limits<std::size_t>::max)()) & RUVIA_LIFETIMEBOUND;
    http1_chunk_decode_result decode(std::string_view, std::size_t = 0) && = delete;
    template <detail::http_temporary_owning_char_string input_type>
    http1_chunk_decode_result decode(input_type&&, std::size_t = 0) & = delete;

    [[nodiscard]] codec_state state() const noexcept;
    // Extracts owned trailers after decode() reported http1_chunk_decode_complete,
    // without copying them before the next decode() or reset() retires them.
    [[nodiscard]] http_header_block extract_trailers() & noexcept;
    http_header_block extract_trailers() && = delete;
    // Starts a new body with the constructed configuration, keeping only
    // small trailer storage.
    void reset() noexcept;

private:
    detail::http1_chunk_framing_core core_;
};

[[nodiscard]] inline http_protocol_error make_http_protocol_error(http1_chunk_decode_error error) noexcept {
    switch (error) {
        case http1_chunk_decode_error::invalid_framing:
            return http_protocol_error(http_status::bad_request, static_text{"invalid_chunked_body"}, "invalid chunked request body");
        case http1_chunk_decode_error::body_limit_exceeded:
            return make_http_protocol_error(http_request_body_failure::too_large);
        case http1_chunk_decode_error::framing_limit_exceeded:
            return http_protocol_error(http_status::content_too_large, static_text{"chunked_framing_too_large"}, "request body framing is too large");
    }
    return http_protocol_error(http_status::bad_request, static_text{"invalid_chunked_body"}, "invalid chunked request body");
}

}  // namespace ruvia
