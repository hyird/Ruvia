#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/decode_step.h"
#include "ruvia/http_codec_memory.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_protocol.h"

namespace ruvia {

// A codec that could not run (for example its native state could not be
// created or reset, or the library reported an internal error). It is an
// internal failure, never a property of the representation; encode and decode
// both throw it, and allocation exceptions retain their original type.
class http_content_codec_error final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

enum class http_content_encode_error : std::uint8_t {
    encoded_size_exceeded,
};

struct http_content_encode_options final {
    std::size_t max_encoded_bytes_{default_max_buffered_body_bytes};
};

struct http_content_decode_options final {
    std::size_t max_decoded_bytes_{default_max_buffered_body_bytes};
    std::size_t max_memory_bytes_{(std::numeric_limits<std::size_t>::max)()};
    http_codec_memory* memory_{nullptr};
};

// gzip members and zstd frames are consumed through the end of input; Brotli
// trailing bytes are rejected. The exact decoded-size cap applies across the
// complete representation, and an identity representation over the cap is
// rejected before allocating. An empty representation decodes to empty content
// for every coding. Codec failures throw http_content_codec_error.
[[nodiscard]] tl::expected<std::string, http_content_decode_error> decode_http_content(http_content_coding coding, std::string_view input, http_content_decode_options options = {});

// Decodes the listed codings in reverse order. gzip members and zstd frames are
// consumed through the end of their input; Brotli trailing bytes are rejected.
// An empty wire representation decodes to empty content; otherwise every
// compressed layer must contain its own coded bytes. The exact decoded-size
// cap applies to every intermediate representation, and each one is released
// before the next stage completes. Codec failures throw http_content_codec_error.
[[nodiscard]] tl::expected<std::string, http_content_decode_error> decode_http_content(std::span<const http_content_coding> codings, std::string_view input, http_content_decode_options options = {});

using http_content_decode_failure = decode_failure<http_content_decode_error>;
using http_content_decode_result = decode_step<decode_need_input, decode_output, decode_complete, http_content_decode_failure>;

// The sole incremental content decoder, also used by transfer decoding and the
// whole-buffer functions above. Input is never retained. Identity output borrows
// input without copying; compressed output borrows the caller's nonempty scratch.
// Compressed input must not overlap scratch. Drop consumed_bytes() and consume output
// before reusing scratch. Drain with decode({}, scratch) before providing more
// input or calling finish_input(); EOF rejects truncated streams. gzip members
// and zstd frames may be concatenated, so only EOF commits their final boundary.
// Empty representations complete at EOF, including compressed codings.
// Every returned byte is within the exact cumulative decoded-size limit.
// Terminal calls repeat their terminal result without consuming input; only
// reset() starts another representation. Exceptions mark the decoder failed
// and retain their original type. memory_ must outlive the decoder.
// A native data error with valid output delivers that output first (state() is
// already failed); the next decode() or finish_input() returns its typed failure.
class http_content_decoder final {
public:
    explicit http_content_decoder(http_content_coding coding, http_content_decode_options options = {});
    ~http_content_decoder();
    http_content_decoder(const http_content_decoder&) = delete;
    http_content_decoder& operator=(const http_content_decoder&) = delete;
    http_content_decoder(http_content_decoder&&) = delete;
    http_content_decoder& operator=(http_content_decoder&&) = delete;

    [[nodiscard]] http_content_decode_result decode(std::string_view input RUVIA_LIFETIMEBOUND, std::span<char> output RUVIA_LIFETIMEBOUND) &;
    http_content_decode_result decode(std::string_view, std::span<char>) && = delete;
    template <detail::http_temporary_owning_char_string input_type>
    http_content_decode_result decode(input_type&&, std::span<char>) & = delete;
    template <std::same_as<char> element_type>
    http_content_decode_result decode(std::initializer_list<element_type>, std::span<char>) & = delete;
    [[nodiscard]] http_content_decode_result finish_input() & noexcept;
    http_content_decode_result finish_input() && = delete;
    [[nodiscard]] codec_state state() const noexcept;
    void reset();

private:
    struct impl_type;
    std::unique_ptr<impl_type> impl_;
};

struct http_content_encoder_options final {
    std::size_t max_memory_bytes_{(std::numeric_limits<std::size_t>::max)()};
    http_codec_memory* memory_{nullptr};
    // nullopt uses the coding's default. gzip/deflate: -1..9, Brotli: 0..11,
    // zstd: ZSTD_minCLevel()..ZSTD_maxCLevel(). identity rejects a level.
    std::optional<int> compression_level_{};
};

// The one content encoder: whole-buffer encode() and incremental write()/
// finish() run the same codec stream. An unknown coding value throws
// std::invalid_argument. options.max_memory_bytes_ bounds native working memory;
// options.memory_ optionally shares a request budget and custom allocator.
// Each write consumes all of its input and appends to caller-owned output; it
// does not retain either view. Input may borrow output. Compressed writes
// snapshot that input before an append can invalidate it.
// Output can be cleared between calls and remains valid after encoder destruction.
// Empty input is valid, including repeated flushes; it does not end the stream.
// Codec failures throw http_content_codec_error; allocation exceptions retain
// their original type when the codec returns through its C API.
// Either failure is terminal because input/output may have
// progressed. Later operations throw std::logic_error. finish() is idempotent;
// writing after successful finish throws std::logic_error without changing output.
// reset() returns an encoder in any phase to a fresh active stream. zlib and
// Zstd reuse their working memory; Brotli has no native reset and rebuilds,
// which may allocate. A reset failure leaves the encoder failed.
class http_content_encoder final {
public:
    explicit http_content_encoder(http_content_coding coding, http_content_encoder_options options = {});
    ~http_content_encoder();
    http_content_encoder(const http_content_encoder&) = delete;
    http_content_encoder& operator=(const http_content_encoder&) = delete;
    http_content_encoder(http_content_encoder&&) = delete;
    http_content_encoder& operator=(http_content_encoder&&) = delete;

    [[nodiscard]] http_content_coding coding() const noexcept {
        return coding_;
    }

    // flush emits pending bytes for low-latency response streams such as SSE.
    void write(std::string_view input, std::string& output, bool flush = false);
    void finish(std::string& output);
    // One complete representation within the exact output cap.
    // encoded_size_exceeded means only that max_encoded_bytes_ would be
    // exceeded; zero permits only a zero-byte encoding. Requires a fresh stream:
    // after an incremental write that consumes input or flushes a codec,
    // encode() throws without changing the stream. reset() before the next
    // representation.
    [[nodiscard]] tl::expected<std::string, http_content_encode_error> encode(std::string_view input, http_content_encode_options options = {});
    void reset();
    [[nodiscard]] bool fresh() const noexcept {
        return phase_ == phase::fresh;
    }
    [[nodiscard]] codec_state state() const noexcept {
        switch (phase_) {
            case phase::fresh:
            case phase::streaming:
                return codec_state::active;
            case phase::finished:
                return codec_state::finished;
            case phase::failed:
                return codec_state::failed;
        }
        std::terminate();
    }

private:
    struct impl_type;
    enum class phase : std::uint8_t {
        fresh,
        streaming,
        finished,
        failed,
    };
    http_content_coding coding_;
    std::unique_ptr<impl_type> impl_;
    phase phase_{phase::fresh};
};

// A fresh http_content_encoder's encode().
[[nodiscard]] tl::expected<std::string, http_content_encode_error> encode_http_content(http_content_coding coding, std::string_view input, http_content_encode_options options = {}, http_content_encoder_options encoder_options = {});

// One fixed window per adjacent pair of active codings in decode_content_layers().
inline constexpr std::size_t http_content_decode_edge_bytes = 4096;

// Synchronous sink receiving decoded chunks from decode_content_layers().
// The caller owns context_ for the duration of the call and must consume each
// borrowed chunk before append_ returns.
struct http_decoded_content_sink final {
    void* context_;
    void (*append_)(void*, std::string_view);
};

// Decodes a nonempty stack of at most max_content_codings supported,
// non-identity codings (in application order) into `sink`. An invalid stack,
// zero memory budget or missing append callback throws std::invalid_argument.
[[nodiscard]] std::optional<http_content_decode_error> decode_content_layers(std::span<const http_content_coding> codings, std::string_view input, http_content_decode_options options, http_decoded_content_sink sink);

namespace detail {

enum class decode_input : std::uint8_t {
    complete,
    transfer,
    streamed,
};

template <decode_input source>
class http_decode_chain;

}  // namespace detail

// A framed multi-layer Content-Encoding stream decoder. Stack and memory
// requirements match decode_content_layers(). The caller owns the reservation
// until destruction. Window growth charges it synchronously on the decoding thread.
class http_content_coding_stack_decoder final {
public:
    static constexpr std::size_t chunk_bytes = 16 * 1024;

    template <typename reservation_type>
    http_content_coding_stack_decoder(std::span<const http_content_coding> codings, http_content_decode_options options, reservation_type& reservation, std::size_t max_ratio = 0) :
        http_content_coding_stack_decoder(codings, options, max_ratio, &reservation, [](void* context, std::size_t bytes) {
            static_cast<reservation_type*>(context)->resize_to(bytes);
        }) {}

    ~http_content_coding_stack_decoder();
    http_content_coding_stack_decoder(const http_content_coding_stack_decoder&) = delete;
    http_content_coding_stack_decoder& operator=(const http_content_coding_stack_decoder&) = delete;

    [[nodiscard]] bool has_pending_work() const noexcept {
        return draining_;
    }
    [[nodiscard]] bool ratio_exceeded() const noexcept {
        return ratio_exceeded_;
    }

    // output_limit must be in [1, scratch.size()]. Wire must not overlap
    // that prefix, or any of scratch for a multi-layer stack. Only the final
    // output borrows scratch past this call. Drain before the next fragment.
    // finish_input() commits EOF, even for empty input; later nonempty wire
    // is invalid. Discard the stream on failure or exception.
    [[nodiscard]] http_content_decode_result decode(std::string_view wire, std::span<char> scratch, std::size_t output_limit);
    [[nodiscard]] std::optional<http_content_decode_error> finish_input() noexcept;

    // One retained chunk, between codecs or across a request read. Until
    // a full window is warranted, charge only the produced prefix. The
    // returned view lasts until the next prepare(), retain() or destruction.
    // A chunk larger than limit throws std::invalid_argument before resizing.
    class window final {
    public:
        [[nodiscard]] std::span<char> prepare(std::span<char> scratch) const noexcept;
        [[nodiscard]] std::string_view retain(std::string_view chunk, std::size_t limit, http_content_coding_stack_decoder& stream);

    private:
        std::unique_ptr<char[]> bytes_;
        std::size_t capacity_{0};
    };

private:
    template <detail::decode_input>
    friend class detail::http_decode_chain;
    using resize_function = void (*)(void*, std::size_t);
    http_content_coding_stack_decoder(std::span<const http_content_coding> codings, http_content_decode_options options, std::size_t max_ratio, void* context, resize_function resize);
    [[nodiscard]] bool exceeds_ratio(std::size_t decoded) const noexcept;

    std::unique_ptr<detail::http_decode_chain<detail::decode_input::streamed>> chain_;
    http_content_decode_options options_;
    std::array<http_content_coding, max_content_codings> codings_;
    std::size_t max_ratio_;
    void* reservation_;
    resize_function resize_;
    std::size_t wire_bytes_{0};
    std::size_t retained_bytes_{0};
    std::uint8_t count_;
    bool draining_{false};
    bool ratio_exceeded_{false};
};

}  // namespace ruvia
