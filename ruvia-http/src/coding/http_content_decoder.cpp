#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>

#include <zstd_errors.h>

#include "coding/http_compression_codec.h"
#include "fields/http_field_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_content_codec.h"

namespace ruvia {

namespace {

constexpr auto invalid_native_content = std::optional{http_content_decode_error::invalid_content};

void validate_content_layers(std::span<const http_content_coding> codings, const http_content_decode_options& options) {
    if (codings.empty() || codings.size() > max_content_codings) {
        throw std::invalid_argument("invalid content-coding stack length");
    }
    for (const auto coding : codings) {
        if (coding == http_content_coding::identity || http_content_coding_token(coding).empty()) {
            throw std::invalid_argument("unsupported content-coding layer");
        }
    }
    if (options.max_memory_bytes_ == 0) {
        throw std::invalid_argument("HTTP content decoder memory budget must be positive");
    }
}

struct native_decode_step final {
    std::size_t consumed_;
    std::size_t produced_;
    bool complete_;
    bool drain_pending_;
    std::optional<http_content_decode_error> failure_;
};

[[nodiscard]] native_decode_step decode_native(detail::zlib_inflate_stream& decoder, std::string_view input, std::span<char> output) {
    auto& stream = decoder.native();
    const detail::zlib_borrow_scope borrow(stream);
    std::size_t supplied = 0;
    detail::zlib_refill_input(stream, input, supplied);
    const auto output_bytes = (std::min)(output.size(), static_cast<std::size_t>((std::numeric_limits<uInt>::max)()));
    char empty_output = 0;
    stream.next_out = reinterpret_cast<Bytef*>(detail::non_null_char_data(output, empty_output));
    stream.avail_out = static_cast<uInt>(output_bytes);
    const int status = inflate(&stream, Z_NO_FLUSH);
    decoder.rethrow_allocation_failure();
    if (status != Z_OK && status != Z_BUF_ERROR && status != Z_STREAM_END && status != Z_DATA_ERROR && status != Z_NEED_DICT) {
        throw http_content_codec_error("zlib content decoding failed");
    }
    const auto failure = status == Z_DATA_ERROR || status == Z_NEED_DICT ? invalid_native_content : std::nullopt;
    return {supplied - stream.avail_in, output_bytes - stream.avail_out, status == Z_STREAM_END, status == Z_OK && stream.avail_out == 0, failure};
}

[[nodiscard]] native_decode_step decode_native(detail::brotli_decoder_stream& decoder, std::string_view input, std::span<char> output) {
    std::size_t available_input = input.size();
    const auto* next_input = reinterpret_cast<const std::uint8_t*>(detail::non_null_char_data(input));
    std::size_t available_output = output.size();
    char empty_output = 0;
    auto* next_output = reinterpret_cast<std::uint8_t*>(detail::non_null_char_data(output, empty_output));
    const auto status = BrotliDecoderDecompressStream(decoder.native(), &available_input, &next_input, &available_output, &next_output, nullptr);
    // Custom allocator exceptions take precedence over the protective native
    // ring-buffer cap, and never escape through the C ABI.
    decoder.rethrow_allocation_failure();
    auto failure = status == BROTLI_DECODER_RESULT_ERROR ? invalid_native_content : std::nullopt;
    if (decoder.native_budget_exceeded()) {
        failure = http_content_decode_error::decoded_size_exceeded;
    }
    // libbrotli can report NEEDS_MORE_INPUT when available_in and available_out
    // both reach zero on the same call while buffered output still awaits drain.
    const bool drain_pending = status == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT ||
        (status == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT && BrotliDecoderHasMoreOutput(decoder.native()) == BROTLI_TRUE);
    return {input.size() - available_input, output.size() - available_output, status == BROTLI_DECODER_RESULT_SUCCESS, drain_pending, failure};
}

[[nodiscard]] native_decode_step decode_native(detail::zstd_decoder_stream& decoder, std::string_view input, std::span<char> output) {
    ZSTD_inBuffer in{detail::non_null_char_data(input), input.size(), 0};
    char empty_output = 0;
    ZSTD_outBuffer out{detail::non_null_char_data(output, empty_output), output.size(), 0};
    const auto status = ZSTD_decompressStream(decoder.native(), &out, &in);
    decoder.rethrow_allocation_failure();
    const bool invalid = ZSTD_isError(status) != 0;
    if (invalid && ZSTD_getErrorCode(status) == ZSTD_error_memory_allocation) {
        throw http_content_codec_error(ZSTD_getErrorName(status));
    }
    const auto failure = invalid ? invalid_native_content : std::nullopt;
    return {in.pos, out.pos, status == 0, status != 0 && out.pos == out.size, failure};
}

}  // namespace

namespace detail {

http_content_decoder_stream::http_content_decoder_stream(http_content_coding coding, const http_content_decode_options& options) :
    options_(options),
    coding_(coding) {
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
        }
        // Only a full native output window can leave bytes to drain without
        // more input. Terminal errors and member boundaries take priority.
        if (!drain_pending_ && consumed == input.size()) {
            return {consumed, decode_need_input{}};
        }
        if (coding_ == http_content_coding::zstd && (!received_input_ || boundary_) && zstd_decoder_stream::exceeds_http_window(input.substr(consumed))) {
            return fail(consumed, http_content_decode_error::invalid_content);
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
        drain_pending_ = step.drain_pending_;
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
    drain_pending_ = false;
    failure_ = http_content_decode_error::invalid_content;
    phase_ = codec_state::active;
}

template <decode_input source>
http_decode_chain<source>::http_decode_chain(std::span<const http_content_coding> codings, http_content_decode_options options) :
    options_(options),
    first_(std::in_place, codings.back(), options_),
    edges_(codings.size() > 1 ? std::make_unique_for_overwrite<edge[]>(codings.size() - 1) : nullptr),
    edge_count_(static_cast<std::uint8_t>(codings.size() - 1)) {
    for (std::size_t i = 0; i < edge_count_; ++i) {
        auto& next = edges_[i];
        next.coding_ = codings[edge_count_ - i - 1];
        if constexpr (source != decode_input::complete) {
            next.downstream_.emplace(next.coding_, options_);
        }
    }
}

template <decode_input source>
http_content_decode_result http_decode_chain<source>::decode(std::string_view wire, output_type output) {
    const auto initial = wire.size();
    while (source != decode_input::complete || first_live_ <= edge_count_) {
        auto* const previous = cursor_ == 0 ? nullptr : &edges_[cursor_ - 1];
        auto* const next = cursor_ == edge_count_ ? nullptr : &edges_[cursor_];
        auto& input = previous ? previous->pending_ : wire;
        auto& stage = previous ? previous->downstream_ : first_;
        if constexpr (source == decode_input::complete) {
            if (!stage) {
                // A nonempty representation must supply a frame to every layer.
                if (input.empty()) {
                    return {initial - wire.size(), http_content_decode_failure(http_content_decode_error::invalid_content)};
                }
                stage.emplace(previous->coding_, options_);
            }
        }

        std::span<char> target;
        if constexpr (source == decode_input::streamed) {
            target = next ? next->window_.prepare(output.scratch_) : output.scratch_.first(output.limit_);
        } else {
            target = next ? std::span<char>(next->window_) : output;
        }
        const http_content_decode_result step = stage->decode(input, target);
        input.remove_prefix(step.consumed_bytes());
        const auto consumed = initial - wire.size();
        const auto* chunk = step.get_if<decode_output>();
        if (step.holds<http_content_decode_failure>() || (source == decode_input::complete && stage->state() == codec_state::failed)) {
            // Only an incremental consumer may observe valid output delivered
            // alongside a native data error, before the typed failure.
            return {consumed, http_content_decode_failure(stage->failure_)};
        }
        if (!chunk && !input.empty()) {
            return {consumed, http_content_decode_failure(http_content_decode_error::invalid_content)};
        }
        if constexpr (source == decode_input::complete) {
            // At known EOF the last chunk lives in the edge, not the codec.
            if (cursor_ == first_live_ && input.empty() && (!chunk || stage->boundary_)) {
                const http_content_decode_result end = stage->finish_input(empty_coded_input::reject);
                if (end.holds<http_content_decode_failure>()) {
                    return end.with_consumed_bytes(consumed);
                }
                stage.reset();
                ++first_live_;
            }
        } else if constexpr (source == decode_input::streamed) {
            auto& stream = output.stream_;
            if (stream.max_ratio_ != 0) {
                if (!previous) {
                    stream.wire_bytes_ = saturating_add(stream.wire_bytes_, step.consumed_bytes());
                }
                if (chunk && stream.exceeds_ratio(stage->decoded_bytes_)) {
                    stream.ratio_exceeded_ = true;
                    return {consumed, http_content_decode_failure(http_content_decode_error::decoded_size_exceeded)};
                }
            }
        }

        if (chunk) {
            if (!next) {
                if constexpr (source == decode_input::streamed) {
                    // Resume at the deepest stage with unread bytes, buffered
                    // output or a deferred error, not at an exhausted decoder.
                    while (cursor_ != 0) {
                        const auto& incoming = edges_[cursor_ - 1];
                        if (!incoming.pending_.empty() || incoming.downstream_->needs_drain()) {
                            break;
                        }
                        --cursor_;
                    }
                    output.stream_.draining_ = cursor_ != 0 || first_->needs_drain();
                }
                return {consumed, *chunk};
            }
            if constexpr (source == decode_input::streamed) {
                next->pending_ = next->window_.retain(chunk->text(), output.scratch_.size(), output.stream_);
            } else {
                next->pending_ = chunk->text();
            }
            ++cursor_;
        } else if (source == decode_input::complete && cursor_ < first_live_) {
            // Propagate EOF through a layer that produced no last chunk.
            ++cursor_;
        } else if (cursor_ != 0) {
            --cursor_;
        } else if constexpr (source == decode_input::streamed) {
            // A self-terminating coding may still be followed by invalid
            // bytes. Only the transport can commit the representation EOF.
            output.stream_.draining_ = false;
            return {consumed, decode_need_input{}};
        } else {
            if (source == decode_input::transfer && step.holds<decode_complete>()) {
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

template <decode_input source>
http_content_decode_result http_decode_chain<source>::finish_input() noexcept
    requires(source != decode_input::complete)
{
    if constexpr (source == decode_input::transfer) {
        // Only the public transfer decoder can receive EOF before draining.
        for (std::size_t i = 0; i < edge_count_; ++i) {
            if (!edges_[i].pending_.empty()) {
                return {0, decode_need_input{}};
            }
        }
    }
    const auto empty_input = first_->received_input_ ? empty_coded_input::reject : empty_coded_input::allow;
    for (std::size_t i = 0; i <= edge_count_; ++i) {
        auto& stage = i == 0 ? first_ : edges_[i - 1].downstream_;
        const http_content_decode_result end = stage->finish_input(empty_input);
        if (end.holds<http_content_decode_failure>()) {
            return end;
        }
    }
    return {0, decode_complete{}};
}

template <decode_input source>
void http_decode_chain<source>::reset()
    requires(source == decode_input::transfer)
{
    first_->reset();
    for (std::size_t i = 0; i < edge_count_; ++i) {
        auto& next = edges_[i];
        next.pending_ = {};
        next.downstream_->reset();
    }
    cursor_ = 0;
}

template class http_decode_chain<decode_input::transfer>;

}  // namespace detail

http_content_coding_stack_decoder::http_content_coding_stack_decoder(std::span<const http_content_coding> codings, http_content_decode_options options, std::size_t max_ratio, void* context, resize_function resize) :
    options_(options),
    max_ratio_(max_ratio),
    reservation_(context),
    resize_(resize),
    count_(static_cast<std::uint8_t>(codings.size())) {
    validate_content_layers(codings, options);
    // With a shared budget, charge native state before the caller sizes
    // its output window against the remaining allowance.
    if (options.memory_ != nullptr) {
        chain_ = std::make_unique<detail::http_decode_chain<detail::decode_input::streamed>>(codings, options);
    } else {
        std::ranges::copy(codings, codings_.begin());
    }
}

http_content_coding_stack_decoder::~http_content_coding_stack_decoder() = default;

std::span<char> http_content_coding_stack_decoder::window::prepare(std::span<char> scratch) const noexcept {
    return capacity_ >= scratch.size() ? std::span<char>(bytes_.get(), scratch.size()) : scratch;
}

std::string_view http_content_coding_stack_decoder::window::retain(std::string_view chunk, std::size_t limit, http_content_coding_stack_decoder& stream) {
    if (chunk.size() > limit) {
        throw std::invalid_argument("content decoding chunk exceeds window limit");
    }
    if (chunk.empty()) {
        return {};
    }
    if (chunk.data() == bytes_.get()) {
        return chunk;
    }
    if (capacity_ < chunk.size()) {
        // No unread bytes survive a refill. Release the old window before
        // reserving its replacement, even on tight budgets.
        const auto capacity = (std::min)(std::bit_ceil(chunk.size()), limit);
        const auto base_retained = stream.retained_bytes_ - capacity_;
        const auto total = base_retained + capacity;
        bytes_.reset();
        capacity_ = 0;
        if (stream.retained_bytes_ != base_retained) {
            stream.retained_bytes_ = base_retained;
            stream.resize_(stream.reservation_, base_retained);
        }
        stream.resize_(stream.reservation_, total);
        try {
            bytes_ = std::make_unique_for_overwrite<char[]>(capacity);
        } catch (...) {
            stream.resize_(stream.reservation_, base_retained);
            throw;
        }
        capacity_ = capacity;
        stream.retained_bytes_ = total;
    }
    // A caller may retain a subview of a previously prepared window.
    std::memmove(bytes_.get(), chunk.data(), chunk.size());
    return {bytes_.get(), chunk.size()};
}

bool http_content_coding_stack_decoder::exceeds_ratio(std::size_t decoded) const noexcept {
    constexpr std::size_t grace_bytes = 1024 * 1024;
    if (decoded <= grace_bytes) {
        return false;
    }
    const auto denominator = (std::max)(std::size_t{1}, wire_bytes_);
    return denominator <= (std::numeric_limits<std::size_t>::max)() / max_ratio_ && decoded > denominator * max_ratio_;
}

http_content_decode_result http_content_coding_stack_decoder::decode(std::string_view wire, std::span<char> scratch, std::size_t output_limit) {
    if (count_ == 0) {
        if (!wire.empty()) {
            return {0, http_content_decode_failure(http_content_decode_error::invalid_content)};
        }
        return {0, decode_complete{}};
    }
    if (output_limit == 0 || output_limit > scratch.size()) {
        throw std::invalid_argument("invalid content decoding output window");
    }
    // Intermediate stages can use the entire scratch buffer.
    const auto writable = count_ == 1 ? output_limit : scratch.size();
    if (detail::http_text_overlaps(wire, std::string_view(scratch.data(), writable))) {
        throw std::invalid_argument("compressed content input overlaps output");
    }
    if (!chain_) {
        chain_ = std::make_unique<detail::http_decode_chain<detail::decode_input::streamed>>(std::span(codings_).first(count_), options_);
    }
    return chain_->decode(wire, {scratch, output_limit, *this});
}

std::optional<http_content_decode_error> http_content_coding_stack_decoder::finish_input() noexcept {
    if (chain_) {
        const auto end = chain_->finish_input();
        if (const auto* failure = end.get_if<http_content_decode_failure>()) {
            return failure->error();
        }
    }
    // Commit EOF even for an empty representation with no lazy chain.
    count_ = 0;
    return std::nullopt;
}

std::optional<http_content_decode_error> decode_content_layers(std::span<const http_content_coding> codings, std::string_view input, http_content_decode_options options, http_decoded_content_sink sink) {
    validate_content_layers(codings, options);
    if (sink.append_ == nullptr) {
        throw std::invalid_argument("content decoding requires an output sink");
    }
    if (input.empty()) {
        return std::nullopt;
    }
    detail::http_decode_chain<detail::decode_input::complete> chain(codings, options);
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

struct http_content_decoder::impl_type final {
    impl_type(http_content_coding coding, http_content_decode_options options) :
        options_(options),
        stream_(coding, options_) {}
    const http_content_decode_options options_;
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
