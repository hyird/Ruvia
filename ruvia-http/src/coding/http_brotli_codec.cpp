#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include <brotli/decode.h>
#include <brotli/encode.h>

#include "coding/http_compression_codec.h"
#include "multiplexed/http_c_library_memory.h"
#include "ruvia/http_content_codec.h"

namespace ruvia::detail {

namespace {

// Upper bound of the per-metablock Huffman groups (256 trees each of the
// literal, command and 520-symbol distance alphabets at alphabet + 376
// four-byte entries, about 2.7 MB in the reference decoder) plus context maps,
// block-type trees and the state itself. It does not depend on the window.
inline constexpr std::size_t brotli_decoder_table_allowance = 3U * 1024U * 1024U;

// The reference decoder sizes its ring buffer as the smallest power of two
// covering the bytes already decoded plus the declared metablock length, and
// grows it by doubling, holding the old ring during the copy. Content that
// fits `max_decoded_bytes` therefore never needs more than three times that
// cap (1 KiB floor) plus write-ahead slack; a larger ring can only serve
// content the cap rejects anyway.
[[nodiscard]] http_c_library_memory make_brotli_decoder_memory(std::size_t max_decoded_bytes, std::size_t max_memory_bytes, http_codec_memory* memory) noexcept {
    constexpr auto unlimited = (std::numeric_limits<std::size_t>::max)();
    constexpr std::size_t ring_floor = 1024;
    constexpr std::size_t ring_slack = 2 * 1024;
    const auto ring_bytes = (std::max)(max_decoded_bytes, ring_floor);
    constexpr auto fixed_cost = ring_slack + brotli_decoder_table_allowance;
    const auto native_budget = ring_bytes > (unlimited - fixed_cost) / 3 ? unlimited : 3 * ring_bytes + fixed_cost;
    return http_c_library_memory((std::min)(native_budget, max_memory_bytes), max_memory_bytes < native_budget, memory);
}

[[nodiscard]] std::size_t estimate_brotli_encoder_working_set(int window_bits, int quality) noexcept {
    constexpr auto max_size = (std::numeric_limits<std::size_t>::max)();
    const auto saturating_add = [](std::size_t left, std::size_t right) noexcept {
        return right > max_size - left ? max_size : left + right;
    };
    const int clamped_quality = std::clamp(quality, BROTLI_MIN_QUALITY, BROTLI_MAX_QUALITY);
    const int clamped_window = std::clamp(window_bits, BROTLI_MIN_WINDOW_BITS, BROTLI_LARGE_MAX_WINDOW_BITS);
    // Size for an unbounded streaming session: input_size must cover at least
    // 2 * max(window, max_input_block) so libbrotli accounts for the full
    // streaming ringbuffer rather than shrinking lgblock to a single window.
    const int stream_input_bits = (std::max)(clamped_window, BROTLI_MAX_INPUT_BLOCK_BITS) + 1;
    const std::size_t stream_input_bytes = stream_input_bits < static_cast<int>(sizeof(std::size_t) * 8) ? (std::size_t{1} << stream_input_bits) : max_size;
    const std::size_t estimate = BrotliEncoderEstimatePeakMemoryUsage(clamped_quality, clamped_window, stream_input_bytes);
    // BrotliEncoderEstimatePeakMemoryUsage excludes the streaming bit-stream
    // output buffer (`storage_`) and transient metablock histogram/state slack.
    constexpr std::size_t streaming_output_allowance = std::size_t{1} << 20;
    if (clamped_quality < 10) {
        return (std::max)(saturating_add(estimate, streaming_output_allowance), std::size_t{4096});
    }
    // Upstream libbrotli adds a hardcoded 200 MiB enwik8 constant for
    // quality >= 10 regardless of window_bits. Replace that constant with the
    // deterministic HQ Zopfli and block-splitter working set for the effective
    // HQ input block (`lgblock = clamp(lgwin, 16, 18)`) plus multi-block
    // command and streaming output headroom.
    constexpr std::size_t brotli_hq_enwik8_allowance = std::size_t{200} << 20;
    const int hq_block_bits = std::clamp(clamped_window, BROTLI_MIN_INPUT_BLOCK_BITS, 18);
    const std::size_t hq_block_bytes = std::size_t{1} << hq_block_bits;
    const std::size_t zopfli_multiplier = clamped_quality == 10 ? 32U : 72U;
    const std::size_t hq_working_set = saturating_add(hq_block_bytes * zopfli_multiplier, streaming_output_allowance * 2);
    if (estimate > brotli_hq_enwik8_allowance) {
        const std::size_t base = estimate - brotli_hq_enwik8_allowance;
        const std::size_t adjusted = saturating_add(base, hq_working_set);
        const std::size_t ceiling = saturating_add(estimate, streaming_output_allowance * 2);
        return (std::max)((std::min)(ceiling, adjusted), std::size_t{4096});
    }
    return (std::max)(saturating_add(estimate, hq_working_set), std::size_t{4096});
}

}  // namespace

brotli_decoder_stream::brotli_decoder_stream(std::size_t max_decoded_bytes, std::size_t max_memory_bytes, http_codec_memory* memory) :
    allocation_(make_brotli_decoder_memory(max_decoded_bytes, max_memory_bytes, memory)),
    state_(BrotliDecoderCreateInstance(&http_c_library_memory::allocate_opaque_first, &http_c_library_memory::deallocate_opaque_first, &allocation_)) {
    if (state_ == nullptr) {
        allocation_.rethrow_if_failed();
    }
}

brotli_decoder_stream::~brotli_decoder_stream() = default;

brotli_encoder_stream::brotli_encoder_stream(int window_bits, std::size_t max_memory_bytes, http_codec_memory* memory, int quality) :
    allocation_(max_memory_bytes, max_memory_bytes != (std::numeric_limits<std::size_t>::max)(), memory),
    state_(nullptr),
    window_bits_(window_bits) {
    allocation_.pre_reserve(estimate_brotli_encoder_working_set(window_bits, quality));
    state_.reset(BrotliEncoderCreateInstance(&http_c_library_memory::allocate_opaque_first, &http_c_library_memory::deallocate_opaque_first, &allocation_));
    if (state_ != nullptr && (BrotliEncoderSetParameter(state_.get(), BROTLI_PARAM_QUALITY, static_cast<std::uint32_t>(quality)) != BROTLI_TRUE || BrotliEncoderSetParameter(state_.get(), BROTLI_PARAM_LGWIN, static_cast<std::uint32_t>(window_bits)) != BROTLI_TRUE)) {
        state_.reset();
    }
    if (state_ == nullptr) {
        allocation_.rethrow_if_failed();
    }
}

brotli_encoder_stream::~brotli_encoder_stream() = default;

bool brotli_encoder_stream::encode(std::string_view input, std::string& output, BrotliEncoderOperation operation, std::size_t max_encoded_bytes) {
    if (!frame_started_) {
        frame_started_ = true;
        if (operation == BROTLI_OPERATION_FINISH) {
            const auto hint = static_cast<std::uint32_t>((std::min)(input.size(), static_cast<std::size_t>((std::numeric_limits<std::uint32_t>::max)())));
            (void)BrotliEncoderSetParameter(state_.get(), BROTLI_PARAM_SIZE_HINT, hint);
            const int effective_lgwin = std::clamp<int>(static_cast<int>(std::bit_width(input.size() | std::size_t{1})), BROTLI_MIN_WINDOW_BITS, window_bits_);
            if (effective_lgwin < window_bits_) {
                (void)BrotliEncoderSetParameter(state_.get(), BROTLI_PARAM_LGWIN, static_cast<std::uint32_t>(effective_lgwin));
            }
        }
    }
    std::size_t available_input = input.size();
    const auto* next_input = reinterpret_cast<const std::uint8_t*>(non_null_char_data(input));
    for (;;) {
        const auto before_input = available_input;
        std::size_t available_output = 0;
        const auto compressed = BrotliEncoderCompressStream(state_.get(), operation, &available_input, &next_input, &available_output, nullptr, nullptr);
        allocation_.rethrow_if_failed();
        if (compressed != BROTLI_TRUE) {
            throw http_content_codec_error("brotli encoding failed");
        }
        std::size_t produced = 0;
        const auto* bytes_value = BrotliEncoderTakeOutput(state_.get(), &produced);
        if (output.size() > max_encoded_bytes || produced > max_encoded_bytes - output.size()) {
            return false;
        }
        // Consume the borrowed block directly into the caller's output before
        // any subsequent encoder call can invalidate it.
        if (produced != 0) {
            output.append(reinterpret_cast<const char*>(bytes_value), produced);
        }
        if (operation == BROTLI_OPERATION_FINISH) {
            if (BrotliEncoderIsFinished(state_.get()) == BROTLI_TRUE) {
                return true;
            }
        } else if (available_input == 0 && BrotliEncoderHasMoreOutput(state_.get()) != BROTLI_TRUE && (operation != BROTLI_OPERATION_FLUSH || produced == 0)) {
            return true;
        }
        if (produced == 0 && available_input == before_input) {
            throw http_content_codec_error("brotli encoder made no progress");
        }
    }
}

}  // namespace ruvia::detail
