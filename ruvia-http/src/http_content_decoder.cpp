#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>

#include <zstd_errors.h>

#include "http_compression_codec.h"
#include "http_content_decode.h"
#include "http_field_text.h"
#include "ruvia/http_content_codec.h"

namespace ruvia {

namespace {

constexpr auto invalid_native_content = std::optional{http_content_decode_error::invalid_content};

struct native_decode_step final {
    std::size_t consumed_;
    std::size_t produced_;
    bool complete_;
    std::optional<http_content_decode_error> failure_;
};

[[nodiscard]] native_decode_step decode_native(detail::zlib_inflate_stream& decoder, std::string_view input, std::span<char> output) {
    auto& stream = decoder.native();
    const detail::zlib_borrow_scope borrow(stream);
    std::size_t supplied = 0;
    detail::zlib_refill_input(stream, input, supplied);
    const auto output_bytes = (std::min)(output.size(), static_cast<std::size_t>((std::numeric_limits<uInt>::max)()));
    stream.next_out = reinterpret_cast<Bytef*>(detail::non_null_char_data(output));
    stream.avail_out = static_cast<uInt>(output_bytes);
    const int status = inflate(&stream, Z_NO_FLUSH);
    decoder.rethrow_allocation_failure();
    if (status != Z_OK && status != Z_BUF_ERROR && status != Z_STREAM_END && status != Z_DATA_ERROR && status != Z_NEED_DICT) {
        throw http_content_codec_error("zlib content decoding failed");
    }
    const auto failure = status == Z_DATA_ERROR || status == Z_NEED_DICT ? invalid_native_content : std::nullopt;
    return {supplied - stream.avail_in, output_bytes - stream.avail_out, status == Z_STREAM_END, failure};
}

[[nodiscard]] native_decode_step decode_native(detail::brotli_decoder_stream& decoder, std::string_view input, std::span<char> output) {
    std::size_t available_input = input.size();
    const auto* next_input = reinterpret_cast<const std::uint8_t*>(detail::non_null_char_data(input));
    std::size_t available_output = output.size();
    auto* next_output = reinterpret_cast<std::uint8_t*>(detail::non_null_char_data(output));
    const auto status = BrotliDecoderDecompressStream(decoder.native(), &available_input, &next_input, &available_output, &next_output, nullptr);
    // Custom allocator exceptions take precedence over the protective native
    // ring-buffer cap, and never escape through the C ABI.
    decoder.rethrow_allocation_failure();
    auto failure = status == BROTLI_DECODER_RESULT_ERROR ? invalid_native_content : std::nullopt;
    if (decoder.native_budget_exceeded()) {
        failure = http_content_decode_error::decoded_size_exceeded;
    }
    return {input.size() - available_input, output.size() - available_output, status == BROTLI_DECODER_RESULT_SUCCESS, failure};
}

[[nodiscard]] native_decode_step decode_native(detail::zstd_decoder_stream& decoder, std::string_view input, std::span<char> output) {
    ZSTD_inBuffer in{detail::non_null_char_data(input), input.size(), 0};
    ZSTD_outBuffer out{detail::non_null_char_data(output), output.size(), 0};
    const auto status = ZSTD_decompressStream(decoder.native(), &out, &in);
    decoder.rethrow_allocation_failure();
    const bool invalid = ZSTD_isError(status) != 0;
    if (invalid && ZSTD_getErrorCode(status) == ZSTD_error_memory_allocation) {
        throw http_content_codec_error(ZSTD_getErrorName(status));
    }
    const auto failure = invalid ? invalid_native_content : std::nullopt;
    return {in.pos, out.pos, status == 0, failure};
}

}  // namespace

namespace detail {

http_content_decoder_stream::http_content_decoder_stream(http_content_coding coding, http_content_decode_options options) :
    coding_(coding),
    options_(options) {
    initialize();
}

void http_content_decoder_stream::initialize() {
    switch (coding_) {
        case http_content_coding::gzip:
        case http_content_coding::deflate:
            stream_.emplace(std::in_place_type<detail::zlib_inflate_stream>, coding_ == http_content_coding::gzip ? detail::zlib_gzip_window_bits : detail::zlib_deflate_window_bits, options_.max_memory_bytes_, options_.memory_);
            break;
        case http_content_coding::brotli:
            stream_.emplace(std::in_place_type<detail::brotli_decoder_stream>, options_.max_decoded_bytes_, options_.max_memory_bytes_, options_.memory_);
            break;
        case http_content_coding::zstd:
            stream_.emplace(std::in_place_type<detail::zstd_decoder_stream>, options_.max_memory_bytes_, options_.memory_);
            break;
        case http_content_coding::identity:
            return;
    }
    std::visit([](const auto& stream) {
        if (!stream.initialized()) {
            throw http_content_codec_error("failed to initialize HTTP content decoder");
        }
    }, *stream_);
}

http_content_decode_result http_content_decoder_stream::fail(std::size_t consumed, http_content_decode_error error) noexcept {
    phase_ = codec_state::failed;
    failure_ = error;
    return {consumed, http_content_decode_failure(error)};
}

http_content_decode_result http_content_decoder_stream::decode_active(std::string_view input, std::span<char> output) {
    if (phase_ == codec_state::failed) {
        return {0, http_content_decode_failure(failure_)};
    }
    if (phase_ == codec_state::finished) {
        return {0, decode_complete{}};
    }
    if (coding_ == http_content_coding::identity) {
        const auto count = (std::min)({input.size(), output.size(), options_.max_decoded_bytes_ - decoded_bytes_});
        if (count != 0) {
            decoded_bytes_ += count;
            return {count, decode_output(input.substr(0, count))};
        }
        if (!input.empty()) {
            return fail(0, http_content_decode_error::decoded_size_exceeded);
        }
        return {0, decode_need_input{}};
    }
    const bool concatenated = coding_ == http_content_coding::gzip || coding_ == http_content_coding::zstd;
    std::size_t consumed = 0;
    for (;;) {
        if (boundary_) {
            if (!concatenated) {
                if (consumed != input.size()) {
                    return fail(consumed, http_content_decode_error::invalid_content);
                }
                phase_ = codec_state::finished;
                return {consumed, decode_complete{}};
            }
            if (consumed == input.size()) {
                return {consumed, decode_need_input{}};
            }
            if (auto* stream = std::get_if<detail::zlib_inflate_stream>(&*stream_)) {
                if (!stream->reset()) {
                    throw http_content_codec_error("failed to reset gzip member decoder");
                }
            }
            // zstd starts the next concatenated frame automatically.
            boundary_ = false;
        }
        if (!received_input_ && input.empty()) {
            return {consumed, decode_need_input{}};
        }
        char probe;
        const auto room = options_.max_decoded_bytes_ - decoded_bytes_;
        const bool probing = room == 0;
        const auto writable = probing ? std::span<char>(&probe, 1) : output.first((std::min)(room, output.size()));
        const auto step = std::visit([&](auto& stream) {
            return decode_native(stream, input.substr(consumed), writable);
        }, *stream_);
        consumed += step.consumed_;
        received_input_ = received_input_ || step.consumed_ != 0;
        boundary_ = step.complete_;
        if (probing && step.produced_ != 0) {
            return fail(consumed, http_content_decode_error::decoded_size_exceeded);
        }
        auto failure = step.failure_;
        if (!failure && boundary_ && !concatenated && consumed != input.size()) {
            failure = http_content_decode_error::invalid_content;
        }
        decoded_bytes_ += step.produced_;
        if (failure) {
            // Preserve valid output and exact input progress even when the
            // native library reports an error in the same call.
            phase_ = codec_state::failed;
            failure_ = *failure;
        }
        if (step.produced_ != 0) {
            return {consumed, decode_output(std::string_view(output.data(), step.produced_))};
        }
        if (failure) {
            return {consumed, http_content_decode_failure(*failure)};
        }
        if (boundary_) {
            continue;
        }
        if (consumed != input.size()) {
            if (step.consumed_ != 0) {
                continue;
            }
            return fail(consumed, http_content_decode_error::invalid_content);
        }
        return {consumed, decode_need_input{}};
    }
}

http_content_decode_result http_content_decoder_stream::decode(std::string_view input, std::span<char> output) {
    try {
        return decode_active(input, output);
    } catch (...) {
        phase_ = codec_state::failed;
        throw;
    }
}

http_content_decode_result http_content_decoder_stream::finish_input(empty_coded_input empty_input) noexcept {
    if (phase_ == codec_state::failed) {
        return {0, http_content_decode_failure(failure_)};
    }
    if (phase_ == codec_state::finished || coding_ == http_content_coding::identity || boundary_ || (!received_input_ && empty_input == empty_coded_input::allow)) {
        phase_ = codec_state::finished;
        return {0, decode_complete{}};
    }
    return fail(0, http_content_decode_error::invalid_content);
}

void http_content_decoder_stream::reset() {
    phase_ = codec_state::failed;
    auto* const native = stream_ ? &*stream_ : nullptr;
    if (auto* zlib = std::get_if<zlib_inflate_stream>(native)) {
        if (!zlib->reset()) {
            throw http_content_codec_error("failed to reset HTTP content decoder");
        }
    } else if (auto* zstd = std::get_if<zstd_decoder_stream>(native)) {
        if (!zstd->reset()) {
            throw http_content_codec_error("failed to reset HTTP content decoder");
        }
    } else {
        initialize();
    }
    decoded_bytes_ = 0;
    received_input_ = false;
    boundary_ = false;
    failure_ = http_content_decode_error::invalid_content;
    phase_ = codec_state::active;
}

http_decode_chain::http_decode_chain(std::span<const http_content_coding> codings, http_content_decode_options options, input_kind kind) :
    first_(std::in_place, codings.back(), options),
    edges_(codings.size() > 1 ? std::make_unique_for_overwrite<edge[]>(codings.size() - 1) : nullptr),
    edge_count_(codings.size() - 1),
    options_(options),
    kind_(kind) {
    for (std::size_t i = 0; i < edge_count_; ++i) {
        auto& edge_value = edges_[i];
        edge_value.coding_ = codings[edge_count_ - i - 1];
        if (kind_ == input_kind::incremental) {
            edge_value.downstream_.emplace(edge_value.coding_, options_);
        }
    }
}

http_content_decode_result http_decode_chain::decode(std::string_view wire, std::span<char> output) {
    const auto initial = wire.size();
    while (first_live_ <= edge_count_) {
        auto* const previous = cursor_ == 0 ? nullptr : &edges_[cursor_ - 1];
        auto* const next = cursor_ == edge_count_ ? nullptr : &edges_[cursor_];
        auto& input = previous ? previous->pending_ : wire;
        auto& stage = previous ? previous->downstream_ : first_;
        if (!stage) {
            // A nonempty representation must supply a frame to every layer.
            if (input.empty()) {
                return {initial - wire.size(), http_content_decode_failure(http_content_decode_error::invalid_content)};
            }
            stage.emplace(previous->coding_, options_);
        }
        const auto step = stage->decode(input, next ? std::span<char>(next->scratch_) : output);
        input.remove_prefix(step.consumed_bytes());
        const auto consumed = initial - wire.size();
        const auto* chunk = step.get_if<decode_output>();
        if (step.holds<http_content_decode_failure>() || (kind_ == input_kind::complete && stage->state() == codec_state::failed)) {
            // A native call can deliver bytes and an error together. Only an
            // incremental consumer may observe that prefix before the failure.
            return {consumed, http_content_decode_failure(stage->failure_)};
        }
        if (!chunk && !input.empty()) {
            // An already finished inner decoder cannot accept a later suffix.
            return {consumed, http_content_decode_failure(http_content_decode_error::invalid_content)};
        }

        // At a known EOF, a frame boundary commits even when the last call
        // produced output. Its bytes live in the edge, not the native stream.
        if (kind_ == input_kind::complete && cursor_ == first_live_ && input.empty() && (!chunk || stage->boundary_)) {
            const auto end = stage->finish_input(empty_coded_input::reject);
            if (end.holds<http_content_decode_failure>()) {
                return end.with_consumed_bytes(consumed);
            }
            stage.reset();
            ++first_live_;
        }
        if (chunk) {
            if (!next) {
                return {consumed, *chunk};
            }
            next->pending_ = chunk->text();
            ++cursor_;
        } else if (cursor_ < first_live_) {
            // Propagate EOF even through a layer that produced no last chunk.
            ++cursor_;
        } else if (cursor_ != 0) {
            --cursor_;
        } else {
            // All edges are drained. Only a self-terminating outer stream can
            // finish a transfer before the caller commits the framing EOF.
            if (step.holds<decode_complete>()) {
                for (std::size_t i = 0; i < edge_count_; ++i) {
                    if (edges_[i].downstream_->state() != codec_state::finished) {
                        return {consumed, decode_need_input{}};
                    }
                }
            }
            return step.with_consumed_bytes(consumed);
        }
    }
    return {initial - wire.size(), decode_complete{}};
}

http_content_decode_result http_decode_chain::finish_input() noexcept {
    for (std::size_t i = 0; i < edge_count_; ++i) {
        if (!edges_[i].pending_.empty()) {
            return {0, decode_need_input{}};
        }
    }
    const auto empty_input = first_->received_input() ? empty_coded_input::reject : empty_coded_input::allow;
    for (std::size_t i = 0; i <= edge_count_; ++i) {
        auto& stage = i == 0 ? first_ : edges_[i - 1].downstream_;
        const auto end = stage->finish_input(empty_input);
        if (end.holds<http_content_decode_failure>()) {
            return end;
        }
    }
    return {0, decode_complete{}};
}

void http_decode_chain::reset() {
    first_->reset();
    for (std::size_t i = 0; i < edge_count_; ++i) {
        auto& edge_value = edges_[i];
        edge_value.pending_ = {};
        edge_value.downstream_->reset();
    }
    cursor_ = 0;
}

std::optional<http_content_decode_error> decode_content_layers(std::span<const http_content_coding> codings, std::string_view input, http_content_decode_options options, decoded_content_sink sink) {
    http_decode_chain chain(codings, options, http_decode_chain::input_kind::complete);
    std::array<char, 16384> scratch;
    for (;;) {
        const auto step = chain.decode(input, scratch);
        input.remove_prefix(step.consumed_bytes());
        if (const auto* chunk = step.get_if<decode_output>()) {
            sink.append_(sink.context_, chunk->text());
        } else if (const auto* failure = step.get_if<http_content_decode_failure>()) {
            return failure->error();
        } else {
            return std::nullopt;
        }
    }
}

}  // namespace detail

struct http_content_decoder::impl_type final {
    impl_type(http_content_coding coding, http_content_decode_options options) :
        stream_(coding, options) {}
    detail::http_content_decoder_stream stream_;
};

http_content_decoder::http_content_decoder(http_content_coding coding, http_content_decode_options options) {
    if (http_content_coding_token(coding).empty()) {
        throw std::invalid_argument("unsupported HTTP content coding");
    }
    if (options.max_memory_bytes_ == 0) {
        throw std::invalid_argument("HTTP content decoder memory budget must be positive");
    }
    impl_ = std::make_unique<impl_type>(coding, options);
}

http_content_decoder::~http_content_decoder() = default;

http_content_decode_result http_content_decoder::decode(std::string_view input, std::span<char> output) & {
    auto& stream = impl_->stream_;
    if (stream.state() == codec_state::active) {
        const char* error = output.empty() ? "content decoding needs output space" : nullptr;
        if (error == nullptr && stream.coding_ != http_content_coding::identity && detail::http_text_overlaps(input, std::string_view(output.data(), output.size()))) {
            error = "compressed content input overlaps output";
        }
        if (error != nullptr) {
            (void)stream.fail(0, http_content_decode_error::invalid_content);
            throw std::invalid_argument(error);
        }
    }
    return stream.decode(input, output);
}

http_content_decode_result http_content_decoder::finish_input() & noexcept {
    return impl_->stream_.finish_input(detail::empty_coded_input::allow);
}

codec_state http_content_decoder::state() const noexcept {
    return impl_->stream_.state();
}

void http_content_decoder::reset() {
    impl_->stream_.reset();
}

}  // namespace ruvia
