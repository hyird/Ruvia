#define ZSTD_STATIC_LINKING_ONLY
#include "coding/http_compression_codec.h"
#undef ZSTD_STATIC_LINKING_ONLY

#include <algorithm>
#include <array>
#include <cstddef>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include <zstd_errors.h>

#include "multiplexed/http_c_library_memory.h"
#include "ruvia/http_content_codec.h"

namespace ruvia::detail {

namespace {

// RFC 9659 §3: HTTP zstd windows never exceed 8 MiB. Decoders must accept
// that window, so it is also the decoder's floor.
inline constexpr int http_zstd_window_log_max = 23;

}  // namespace

zstd_decoder_stream::zstd_decoder_stream(std::size_t max_memory_bytes, http_codec_memory* memory) :
    allocation_(max_memory_bytes, max_memory_bytes != (std::numeric_limits<std::size_t>::max)(), memory),
    stream_(ZSTD_createDStream_advanced(ZSTD_customMem{&http_c_library_memory::allocate_opaque_first, &http_c_library_memory::deallocate_opaque_first, &allocation_})) {
    if (stream_ != nullptr && (ZSTD_isError(ZSTD_initDStream(stream_.get())) != 0 || ZSTD_isError(ZSTD_DCtx_setParameter(stream_.get(), ZSTD_d_windowLogMax, http_zstd_window_log_max)) != 0)) {
        stream_.reset();
    }
    if (stream_ == nullptr) {
        allocation_.rethrow_if_failed();
    }
}

zstd_decoder_stream::~zstd_decoder_stream() = default;

bool zstd_decoder_stream::exceeds_http_window(std::string_view input) noexcept {
    // A complete frame that fits the output can take libzstd's single-pass
    // path, where ZSTD_d_windowLogMax does not apply. Split headers always
    // go through the streaming window check.
    ZSTD_frameHeader header;
    return ZSTD_getFrameHeader(&header, input.data(), input.size()) == 0 && header.frameType == ZSTD_frame && header.windowSize > (1ULL << http_zstd_window_log_max);
}

bool zstd_decoder_stream::reset() noexcept {
    allocation_.clear_allocation_failure();
    return stream_ != nullptr && ZSTD_isError(ZSTD_DCtx_reset(stream_.get(), ZSTD_reset_session_only)) == 0;
}

zstd_encoder_stream::zstd_encoder_stream(std::size_t max_memory_bytes, http_codec_memory* memory, int level) :
    allocation_(max_memory_bytes, max_memory_bytes != (std::numeric_limits<std::size_t>::max)(), memory),
    context_(ZSTD_createCCtx_advanced(ZSTD_customMem{&http_c_library_memory::allocate_opaque_first, &http_c_library_memory::deallocate_opaque_first, &allocation_})) {
    // The level picks its own window (and adapts it to a known source size).
    // RFC 9659's 8 MiB is only a ceiling; pinning it would also fix the
    // streaming input buffer at the window size for every pooled encoder.
    const bool window_exceeds_http_limit = ZSTD_getCParams(level, ZSTD_CONTENTSIZE_UNKNOWN, 0).windowLog > static_cast<unsigned>(http_zstd_window_log_max);
    if (context_ != nullptr && (ZSTD_isError(ZSTD_CCtx_setParameter(context_.get(), ZSTD_c_compressionLevel, level)) != 0 || (window_exceeds_http_limit && ZSTD_isError(ZSTD_CCtx_setParameter(context_.get(), ZSTD_c_windowLog, http_zstd_window_log_max)) != 0))) {
        context_.reset();
    }
    if (context_ == nullptr) {
        allocation_.rethrow_if_failed();
    }
}

zstd_encoder_stream::~zstd_encoder_stream() = default;

bool zstd_encoder_stream::reset() noexcept {
    allocation_.clear_allocation_failure();
    frame_started_ = false;
    return context_ != nullptr && ZSTD_isError(ZSTD_CCtx_reset(context_.get(), ZSTD_reset_session_only)) == 0;
}

bool zstd_encoder_stream::encode(std::string_view input, std::string& output, ZSTD_EndDirective operation, std::size_t max_encoded_bytes) {
    if (output.size() > max_encoded_bytes) {
        return false;
    }
    if (!frame_started_) {
        if (operation == ZSTD_e_end) {
            (void)ZSTD_CCtx_setPledgedSrcSize(context_.get(), input.size());
        }
        frame_started_ = true;
    }
    ZSTD_inBuffer input_buffer{non_null_char_data(input), input.size(), 0};
    // Uninitialized scratch: only the bytes zstd produced are copied out.
    std::array<char, 16384> buffer;
    for (;;) {
        // At the cap, a one-byte probe distinguishes "already complete" from
        // "more output pending" without letting a byte past the cap through.
        const auto room = max_encoded_bytes - output.size();
        const bool probing = room == 0;
        const auto writable = probing ? std::size_t{1} : (std::min)(buffer.size(), room);
        ZSTD_outBuffer output_buffer{buffer.data(), writable, 0};
        const auto before_input = input_buffer.pos;
        const auto remaining = ZSTD_compressStream2(context_.get(), &output_buffer, &input_buffer, operation);
        allocation_.rethrow_if_failed();
        if (ZSTD_isError(remaining) != 0) {
            throw http_content_codec_error(ZSTD_getErrorName(remaining));
        }
        if (probing && output_buffer.pos != 0) {
            return false;
        }
        if (output_buffer.pos != 0) {
            output.append(buffer.data(), output_buffer.pos);
        }
        const bool input_consumed = input_buffer.pos == input_buffer.size;
        if (input_consumed && (operation == ZSTD_e_continue ? output_buffer.pos < writable : remaining == 0)) {
            if (operation == ZSTD_e_end) {
                frame_started_ = false;
            }
            return true;
        }
        if (probing) {
            return false;
        }
        if (output_buffer.pos == 0 && input_buffer.pos == before_input) {
            throw http_content_codec_error("Zstd content encoder made no progress");
        }
    }
}

}  // namespace ruvia::detail
