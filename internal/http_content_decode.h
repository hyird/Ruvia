#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

#include "ruvia/http_content_codec.h"

namespace ruvia::detail {

// One fixed window per adjacent pair of active codings. The Web caller
// charges these windows and appends the final chunks to its accounted string.
inline constexpr std::size_t decode_edge_bytes = 4096;

// Both spans are nonempty; codings are validated, in application order and
// omit identity. The caller owns context for the duration of this call. Each
// append runs synchronously and must consume its borrowed chunk before return.
struct decoded_content_sink final {
    void* context_;
    void (*append_)(void*, std::string_view);
};

[[nodiscard]] std::optional<http_content_decode_error> decode_content_layers(std::span<const http_content_coding> codings, std::string_view input, http_content_decode_options options, decoded_content_sink sink);

enum class decode_input : std::uint8_t { complete,
    transfer,
    streamed };

template <decode_input source>
class http_decode_chain;

// A framed Content-Encoding stream. The caller supplies a nonempty, validated
// stack without identity and owns the reservation until destruction. Window
// growth charges it synchronously on the decoding thread.
class streamed_content_decoder final {
public:
    static constexpr std::size_t chunk_bytes = 16 * 1024;

    template <typename reservation_type>
    streamed_content_decoder(std::span<const http_content_coding> codings, http_content_decode_options options, reservation_type& reservation, std::size_t max_ratio = 0) :
        streamed_content_decoder(codings, options, max_ratio, &reservation, [](void* context, std::size_t bytes) {
            static_cast<reservation_type*>(context)->resize_to(bytes);
        }) {}

    ~streamed_content_decoder();
    streamed_content_decoder(const streamed_content_decoder&) = delete;
    streamed_content_decoder& operator=(const streamed_content_decoder&) = delete;

    [[nodiscard]] bool has_pending_work() const noexcept {
        return draining_;
    }
    [[nodiscard]] bool ratio_exceeded() const noexcept {
        return ratio_exceeded_;
    }

    // Only the final output borrows scratch past this call. Drain before the
    // next wire fragment; only finish_input() commits the framing EOF. Discard
    // the stream on failure or exception: a codec may already have advanced.
    [[nodiscard]] http_content_decode_result decode(std::string_view wire, std::span<char> scratch, std::size_t output_limit);
    [[nodiscard]] std::optional<http_content_decode_error> finish_input() noexcept;

    // One retained chunk, between codecs or across a request read. Until
    // a full window is warranted, charge only the produced prefix. The
    // returned view lasts until the next prepare() or window destruction.
    class window final {
    public:
        [[nodiscard]] std::span<char> prepare(std::span<char> scratch) const noexcept;
        [[nodiscard]] std::string_view retain(std::string_view chunk, std::size_t limit, streamed_content_decoder& stream);

    private:
        std::unique_ptr<char[]> bytes_;
        std::size_t capacity_{0};
    };

private:
    template <decode_input>
    friend class http_decode_chain;
    using resize_function = void (*)(void*, std::size_t);
    streamed_content_decoder(std::span<const http_content_coding> codings, http_content_decode_options options, std::size_t max_ratio, void* context, resize_function resize);
    [[nodiscard]] bool exceeds_ratio(std::size_t decoded) const noexcept;

    std::unique_ptr<http_decode_chain<decode_input::streamed>> chain_;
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

}  // namespace ruvia::detail
