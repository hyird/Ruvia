#include "ruvia/http_content_codec.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include <brotli/encode.h>
#include <zlib.h>
#include <zstd.h>

#include "http_compression_codec.h"
#include "http_field_text.h"
#include "ruvia/http_content_coding.h"

namespace ruvia {

namespace {

using encoder_stream = std::variant<std::monostate, detail::zlib_deflate_stream, detail::brotli_encoder_stream, detail::zstd_encoder_stream>;

struct encoder_stream_options final {
    std::size_t max_memory_bytes_;
    http_codec_memory* memory_;
    int compression_level_;
};

[[nodiscard]] std::optional<int> resolve_encoder_level(http_content_coding coding, std::optional<int> requested_level) {
    switch (coding) {
        case http_content_coding::gzip:
        case http_content_coding::deflate:
            if (!requested_level || (*requested_level >= Z_DEFAULT_COMPRESSION && *requested_level <= Z_BEST_COMPRESSION)) {
                return requested_level.value_or(Z_DEFAULT_COMPRESSION);
            }
            break;
        case http_content_coding::brotli:
            if (!requested_level || (*requested_level >= BROTLI_MIN_QUALITY && *requested_level <= BROTLI_MAX_QUALITY)) {
                return requested_level.value_or(5);
            }
            break;
        case http_content_coding::zstd:
            if (!requested_level || (*requested_level >= ZSTD_minCLevel() && *requested_level <= ZSTD_maxCLevel())) {
                return requested_level.value_or(ZSTD_CLEVEL_DEFAULT);
            }
            break;
        case http_content_coding::identity:
            if (!requested_level) {
                return std::nullopt;
            }
            break;
        default:
            throw std::invalid_argument("unsupported HTTP content coding");
    }
    throw std::invalid_argument("invalid HTTP content compression level");
}

void emplace_encoder_stream(encoder_stream& target, http_content_coding coding, const encoder_stream_options& options) {
    switch (coding) {
        case http_content_coding::gzip:
        case http_content_coding::deflate: {
            auto& stream = target.emplace<detail::zlib_deflate_stream>(options.compression_level_, coding == http_content_coding::gzip ? detail::zlib_gzip_window_bits : detail::zlib_deflate_window_bits, detail::zlib_default_mem_level, Z_DEFAULT_STRATEGY, options.max_memory_bytes_, options.memory_);
            if (!stream.initialized()) {
                target.emplace<std::monostate>();
                throw http_content_codec_error("failed to initialize zlib content encoder");
            }
            return;
        }
        case http_content_coding::brotli: {
            auto& stream = target.emplace<detail::brotli_encoder_stream>(detail::brotli_stream_window_bits, options.max_memory_bytes_, options.memory_, options.compression_level_);
            if (!stream.initialized()) {
                target.emplace<std::monostate>();
                throw http_content_codec_error("failed to initialize Brotli content encoder");
            }
            return;
        }
        case http_content_coding::zstd: {
            auto& stream = target.emplace<detail::zstd_encoder_stream>(options.max_memory_bytes_, options.memory_, options.compression_level_);
            if (!stream.initialized()) {
                target.emplace<std::monostate>();
                throw http_content_codec_error("failed to initialize Zstd content encoder");
            }
            return;
        }
        case http_content_coding::identity:
            break;
    }
    std::terminate();
}

enum class content_encode_step : std::uint8_t { append,
    flush,
    finish };

[[nodiscard]] bool encode_stream(detail::zlib_deflate_stream& deflater, std::string_view input, std::string& output, content_encode_step step, std::size_t max_encoded_bytes) {
    const int operation = step == content_encode_step::finish ? Z_FINISH : (step == content_encode_step::flush ? Z_SYNC_FLUSH : Z_NO_FLUSH);
    std::array<char, 16384> scratch;
    const auto status = deflater.encode(input, output, scratch, operation, max_encoded_bytes);
    if (status == detail::zlib_encode_status::stream_error) {
        throw http_content_codec_error("zlib content encoding failed");
    }
    if (status == detail::zlib_encode_status::no_progress) {
        throw http_content_codec_error("zlib content encoder made no progress");
    }
    return status == detail::zlib_encode_status::complete;
}

[[nodiscard]] bool encode_stream(detail::brotli_encoder_stream& encoder, std::string_view input, std::string& output, content_encode_step step, std::size_t max_encoded_bytes) {
    const auto operation = step == content_encode_step::finish ? BROTLI_OPERATION_FINISH : (step == content_encode_step::flush ? BROTLI_OPERATION_FLUSH : BROTLI_OPERATION_PROCESS);
    return encoder.encode(input, output, operation, max_encoded_bytes);
}

[[nodiscard]] bool encode_stream(detail::zstd_encoder_stream& encoder, std::string_view input, std::string& output, content_encode_step step, std::size_t max_encoded_bytes) {
    const auto operation = step == content_encode_step::finish ? ZSTD_e_end : (step == content_encode_step::flush ? ZSTD_e_flush : ZSTD_e_continue);
    return encoder.encode(input, output, operation, max_encoded_bytes);
}

}  // namespace

// One pinned codec stream per non-identity encoder. A failed initialization
// unwinds through the stream destructor, including an exception captured at
// the C ABI.
struct http_content_encoder::impl_type final {
    impl_type(http_content_coding coding, encoder_stream_options options) :
        coding_(coding),
        options_(options) {
        ensure_stream();
    }

    // False means output would exceed `max_output_bytes` in total.
    [[nodiscard]] bool encode(std::string_view input, std::string& output, content_encode_step step, std::size_t max_output_bytes) {
        ensure_stream();
        if (auto* deflater = std::get_if<detail::zlib_deflate_stream>(&stream_)) {
            return encode_stream(*deflater, input, output, step, max_output_bytes);
        }
        if (auto* brotli = std::get_if<detail::brotli_encoder_stream>(&stream_)) {
            return encode_stream(*brotli, input, output, step, max_output_bytes);
        }
        if (auto* zstd = std::get_if<detail::zstd_encoder_stream>(&stream_)) {
            return encode_stream(*zstd, input, output, step, max_output_bytes);
        }
        std::terminate();
    }

    void reset() {
        if (auto* deflater = std::get_if<detail::zlib_deflate_stream>(&stream_)) {
            if (!deflater->reset()) {
                stream_.emplace<std::monostate>();
                throw http_content_codec_error("failed to reset zlib content encoder");
            }
            return;
        }
        if (auto* encoder = std::get_if<detail::zstd_encoder_stream>(&stream_)) {
            if (!encoder->reset()) {
                stream_.emplace<std::monostate>();
                throw http_content_codec_error("failed to reset Zstd content encoder");
            }
            return;
        }
        // libbrotli has no native state reset; rebuild a fresh stream.
        stream_.emplace<std::monostate>();
        ensure_stream();
    }

    void ensure_stream() {
        if (!std::holds_alternative<std::monostate>(stream_) && !stream_.valueless_by_exception()) {
            return;
        }
        emplace_encoder_stream(stream_, coding_, options_);
    }

    encoder_stream stream_;
    const http_content_coding coding_;
    const encoder_stream_options options_;
};

http_content_encoder::http_content_encoder(http_content_coding coding, http_content_encoder_options options) :
    coding_(coding) {
    if (options.max_memory_bytes_ == 0) {
        throw std::invalid_argument("HTTP content encoder memory budget must be positive");
    }
    if (const auto level = resolve_encoder_level(coding_, options.compression_level_)) {
        const encoder_stream_options stream_options{
            .max_memory_bytes_ = options.max_memory_bytes_,
            .memory_ = options.memory_,
            .compression_level_ = *level,
        };
        impl_ = std::make_unique<impl_type>(coding_, stream_options);
    }
}

http_content_encoder::~http_content_encoder() = default;

void http_content_encoder::write(std::string_view input, std::string& output, bool flush) {
    if (phase_ == phase::finished || phase_ == phase::failed) {
        throw std::logic_error("HTTP content encoder is no longer writable");
    }
    if (input.empty() && (impl_ == nullptr || !flush)) {
        return;
    }
    phase_ = phase::streaming;
    try {
        if (impl_ == nullptr) {
            detail::http_append_text_source(input, output).append(output);
        } else {
            // An unlimited cap cannot be exceeded.
            const auto step = flush ? content_encode_step::flush : content_encode_step::append;
            if (detail::http_text_aliases_string(input, output)) {
                // Appending codec output can reallocate the caller's string
                // before all input has been consumed. Own only this aliasing
                // case; independent input keeps the direct encoding path.
                const std::string owned_input(input);
                (void)impl_->encode(owned_input, output, step, (std::numeric_limits<std::size_t>::max)());
            } else {
                (void)impl_->encode(input, output, step, (std::numeric_limits<std::size_t>::max)());
            }
        }
    } catch (...) {
        phase_ = phase::failed;
        throw;
    }
}

void http_content_encoder::finish(std::string& output) {
    if (phase_ == phase::finished) {
        return;
    }
    if (phase_ == phase::failed) {
        throw std::logic_error("HTTP content encoder has failed");
    }
    try {
        if (impl_ != nullptr) {
            (void)impl_->encode({}, output, content_encode_step::finish, (std::numeric_limits<std::size_t>::max)());
        }
        phase_ = phase::finished;
    } catch (...) {
        phase_ = phase::failed;
        throw;
    }
}

tl::expected<std::string, http_content_encode_error> http_content_encoder::encode(std::string_view input, http_content_encode_options options) {
    if (phase_ != phase::fresh) {
        throw std::logic_error("whole-buffer encoding requires a fresh HTTP content encoder");
    }
    std::string output;
    bool fits = false;
    try {
        if (impl_ == nullptr) {
            fits = input.size() <= options.max_encoded_bytes_;
            if (fits) {
                output.assign(input);
            }
        } else {
            if (!input.empty() && options.max_encoded_bytes_ != 0) {
                output.reserve((std::min)(options.max_encoded_bytes_, (std::min)(std::size_t{65536}, (std::max)(std::size_t{64}, input.size() / 2))));
            }
            fits = impl_->encode(input, output, content_encode_step::finish, options.max_encoded_bytes_);
        }
    } catch (...) {
        phase_ = phase::failed;
        throw;
    }
    phase_ = phase::finished;
    if (!fits) {
        return tl::unexpected(http_content_encode_error::encoded_size_exceeded);
    }
    return output;
}

void http_content_encoder::reset() {
    if (impl_ != nullptr) {
        try {
            impl_->reset();
        } catch (...) {
            phase_ = phase::failed;
            throw;
        }
    }
    phase_ = phase::fresh;
}

http_content_codecs::http_content_codecs(http_content_encoder_options options) :
    options_(options) {
    if (options_.max_memory_bytes_ == 0) {
        throw std::invalid_argument("HTTP content encoder memory budget must be positive");
    }
}

http_content_codecs::~http_content_codecs() = default;

http_content_codecs::encoder_pool_type* http_content_codecs::pool(http_content_coding coding) {
    switch (coding) {
        case http_content_coding::gzip:
            return &gzip_;
        case http_content_coding::deflate:
            return &deflate_;
        case http_content_coding::zstd:
            return &zstd_;
        case http_content_coding::brotli:
        case http_content_coding::identity:
            return nullptr;
    }
    throw std::invalid_argument("unsupported HTTP content coding");
}

http_content_encoder_lease http_content_codecs::acquire_encoder(http_content_coding coding) & {
    auto* const encoders = pool(coding);
    if (encoders != nullptr && encoders->count_ != 0) {
        return http_content_encoder_lease(*this, std::move(encoders->free_[--encoders->count_]));
    }
    return http_content_encoder_lease(*this, std::make_unique<http_content_encoder>(coding, options_));
}

void http_content_codecs::release_encoder(std::unique_ptr<http_content_encoder> encoder) noexcept {
    if (encoder == nullptr || !encoder->recyclable()) {
        return;
    }
    auto* const encoders = pool(encoder->coding());
    if (encoders != nullptr && encoders->count_ < encoders->free_.size()) {
        try {
            if (encoder->needs_reset()) {
                encoder->reset();
            }
            // An allocator callback during reset may return another lease.
            if (encoders->count_ < encoders->free_.size()) {
                encoders->free_[encoders->count_++] = std::move(encoder);
            }
        } catch (...) {
            // An encoder that cannot reset is destroyed instead of pooled.
        }
    }
}

namespace {

[[nodiscard]] tl::expected<std::string, http_content_decode_error> decode_content_stage(http_content_coding coding, std::string_view input, http_content_decode_options options) {
    // The caller validates the coding and handles empty input before allocating.
    detail::http_content_decoder_stream decoder(coding, options);
    std::string output;
    std::array<char, 16384> scratch;
    for (;;) {
        const auto step = decoder.decode(input, scratch);
        input.remove_prefix(step.consumed_bytes());
        if (const auto* chunk = step.get_if<decode_output>()) {
            detail::reserve_geometric(output, output.size() + chunk->text().size());
            output.append(chunk->text());
            continue;
        }
        if (const auto* failure = step.get_if<http_content_decode_failure>()) {
            return tl::unexpected(failure->error());
        }
        if (step.holds<decode_complete>()) {
            return output;
        }
        if (!input.empty()) {
            continue;
        }
        const auto end = decoder.finish_input(detail::empty_coded_input::reject);
        if (const auto* failure = end.get_if<http_content_decode_failure>()) {
            return tl::unexpected(failure->error());
        }
        return output;
    }
}

}  // namespace

tl::expected<std::string, http_content_encode_error> encode_http_content(http_content_coding coding, std::string_view input, http_content_encode_options options, http_content_encoder_options encoder_options) {
    http_content_encoder encoder(coding, encoder_options);
    return encoder.encode(input, options);
}

tl::expected<std::string, http_content_decode_error> decode_http_content(http_content_coding coding, std::string_view input, http_content_decode_options options) {
    return decode_http_content(std::span<const http_content_coding>(&coding, 1), input, options);
}

tl::expected<std::string, http_content_decode_error> decode_http_content(std::span<const http_content_coding> codings, std::string_view input, http_content_decode_options options) {
    if (options.max_memory_bytes_ == 0) {
        throw std::invalid_argument("HTTP content decoder memory budget must be positive");
    }
    if (codings.size() > max_content_codings) {
        return tl::unexpected(http_content_decode_error::unsupported_coding);
    }
    // Identity stages borrow their input; enforce their limit without copying.
    std::optional<std::string> current;
    for (auto coding = codings.rbegin(); coding != codings.rend(); ++coding) {
        const std::string_view source_value = current.has_value() ? std::string_view(*current) : input;
        if (*coding == http_content_coding::identity) {
            if (source_value.size() > options.max_decoded_bytes_) {
                return tl::unexpected(http_content_decode_error::decoded_size_exceeded);
            }
            continue;
        }
        if (http_content_coding_token(*coding).empty()) {
            return tl::unexpected(http_content_decode_error::unsupported_coding);
        }
        if (source_value.empty()) {
            // Only a genuinely empty wire representation may omit coding frames.
            if (!input.empty()) {
                return tl::unexpected(http_content_decode_error::invalid_content);
            }
            continue;
        }
        auto stage = decode_content_stage(*coding, source_value, options);
        if (!stage) {
            return tl::unexpected(stage.error());
        }
        current = std::move(*stage);
    }
    if (current.has_value()) {
        return std::move(*current);
    }
    if (input.size() > options.max_decoded_bytes_) {
        return tl::unexpected(http_content_decode_error::decoded_size_exceeded);
    }
    return std::string(input);
}

}  // namespace ruvia
