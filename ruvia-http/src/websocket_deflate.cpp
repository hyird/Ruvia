#include "websocket_deflate.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include <zlib.h>

#include "http_compression_codec.h"
#include "http_field_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/http_protocol.h"
#include "ruvia/websocket_connection.h"

namespace ruvia::detail {

namespace {

// RFC 7692 framing shared by per-connection codecs and the shared codec set.
// The owner decides when to reset the codec between messages.

// zlib cannot emit an 8-bit raw window, so an 8-bit sender window uses zlib's
// 9-bit window restricted to Huffman coding, which never refers back at all.
[[nodiscard]] constexpr int websocket_deflate_zlib_window_bits(int window_bits) noexcept {
    return -(std::max)(window_bits, 9);
}

[[nodiscard]] constexpr int websocket_deflate_zlib_strategy(int window_bits) noexcept {
    return window_bits == 8 ? Z_HUFFMAN_ONLY : Z_DEFAULT_STRATEGY;
}

// Compresses a message, or one fragment of it, up to a sync flush and appends
// the raw-DEFLATE blocks to `out`. At the message end the trailing
// 0x00 0x00 0xFF 0xFF flush marker is removed (RFC 7692 §7.2.1); earlier
// fragments keep it, which the receiver inflates as an empty stored block.
[[nodiscard]] inline bool websocket_deflate_message(zlib_deflate_stream& deflater, std::string_view input, std::string& out, bool message_end = true) {
    std::optional<std::string> owned_input;
    if (http_text_aliases_string(input, out)) {
        input = owned_input.emplace(input);
    }
    const auto start = out.size();
    std::array<char, 4096> scratch;
    if (deflater.encode(input, out, scratch, Z_SYNC_FLUSH) != zlib_encode_status::complete) {
        return false;
    }
    if (!message_end) {
        return true;
    }
    if (out.size() - start >= 4) {
        out.resize(out.size() - 4);
    }
    if (out.size() == start) {
        out.push_back('\0');
    }
    return true;
}

// One inflate pass over input; the message limit covers everything appended
// to `out` since `start`. A null `storage` grows `out` uncharged.
[[nodiscard]] inline websocket_inflate_status websocket_inflate_chunk(zlib_inflate_stream& inflater, std::string_view input, std::string& out, std::size_t start, protocol_byte_limit message_limit, websocket_receive_storage* storage, bool& ended_at_stream_end) {
    ended_at_stream_end = false;
    auto& stream = inflater.native();
    const zlib_borrow_scope borrow(stream);
    stream.avail_in = 0;
    std::size_t supplied = 0;
    std::array<char, 8192> buffer;
    for (;;) {
        zlib_refill_input(stream, input, supplied);
        const auto before_input = stream.avail_in;
        stream.next_out = reinterpret_cast<Bytef*>(buffer.data());
        stream.avail_out = static_cast<uInt>(buffer.size());
        const int status = inflate(&stream, Z_NO_FLUSH);
        if (status != Z_STREAM_END && status != Z_OK && status != Z_BUF_ERROR) {
            inflater.rethrow_allocation_failure();
            return websocket_inflate_status::error;
        }
        const auto produced = buffer.size() - stream.avail_out;
        if (message_limit.addition_exceeds(out.size() - start, produced)) {
            return websocket_inflate_status::too_large;
        }
        if (storage != nullptr && !storage->reserve(websocket_receive_storage::slot::inflate, out, out.size() + produced)) {
            return websocket_inflate_status::too_large;
        }
        out.append(buffer.data(), produced);
        // RFC 7692 permits BFINAL=1 followed by another DEFLATE stream.
        // Preserve the LZ77 window across streams, including takeover
        // history, while discarding the terminated stream's padding bits.
        ended_at_stream_end = (status == Z_STREAM_END && stream.avail_in == 0 && supplied == input.size());
        if (status == Z_STREAM_END && inflateResetKeep(&stream) != Z_OK) {
            return websocket_inflate_status::error;
        }
        if (stream.avail_out != 0 && stream.avail_in == 0 && supplied == input.size()) {
            break;
        }
        if (produced == 0 && stream.avail_in == before_input && !(stream.avail_in == 0 && supplied < input.size())) {
            return websocket_inflate_status::error;
        }
    }
    return websocket_inflate_status::ok;
}

// Decompresses a whole message: appends the 0x00 0x00 0xFF 0xFF marker that
// the sender stripped, then raw-inflates into `out`, bounded by one explicit
// message limit across the appended bytes to defuse decompression bombs
// (RFC 7692 §7.2.2).
[[nodiscard]] inline websocket_inflate_status websocket_inflate_message(zlib_inflate_stream& inflater, std::string_view input, std::string& out, protocol_byte_limit message_limit, websocket_receive_storage* storage) {
    static constexpr std::array<unsigned char, 4> flush_marker{0x00, 0x00, 0xFF, 0xFF};
    std::optional<std::string> owned_input;
    if (http_text_aliases_string(input, out)) {
        input = owned_input.emplace(input);
    }
    const auto start = out.size();
    bool ignored_end = false;
    if (const auto result_value = websocket_inflate_chunk(inflater, input, out, start, message_limit, storage, ignored_end); result_value != websocket_inflate_status::ok) {
        return result_value;
    }
    bool ended_at_stream_end = false;
    if (const auto result_value = websocket_inflate_chunk(inflater, {reinterpret_cast<const char*>(flush_marker.data()), flush_marker.size()}, out, start, message_limit, storage, ended_at_stream_end); result_value != websocket_inflate_status::ok) {
        return result_value;
    }
    // zlib reports bit 128 at a non-final DEFLATE block boundary, whereas a
    // BFINAL=1 block (permitted by RFC 7692 §7.2.1) ends with Z_STREAM_END.
    return ended_at_stream_end || (inflater.native().data_type & 128) != 0 ? websocket_inflate_status::ok : websocket_inflate_status::error;
}

[[nodiscard]] websocket_inflate_status inflate_shared_message(std::unique_ptr<zlib_inflate_stream>& slot, int window_bits, std::string_view input, std::string& out, protocol_byte_limit message_limit, websocket_receive_storage* storage) {
    auto* const codec = acquire_codec(slot, -window_bits);
    if (codec == nullptr) {
        return websocket_inflate_status::error;
    }
    const codec_reset_guard reset_guard(slot);
    return websocket_inflate_message(*codec, input, out, message_limit, storage);
}

}  // namespace

websocket_deflate::websocket_deflate(options config) noexcept :
    options_(config) {}

websocket_deflate::~websocket_deflate() = default;

bool websocket_deflate::compress(std::string_view input, websocket_fragment_position position, std::string& out) {
    const bool whole = position == websocket_fragment_position::whole;
    if (whole && !options_.send_.context_takeover_ && options_.shared_ != nullptr) {
        return options_.shared_->deflate_message(input, out, {.compression_level_ = options_.deflater_.compression_level_, .window_bits_ = options_.send_.window_bits_});
    }
    if (deflater_ && !options_.send_.context_takeover_ && (whole || position == websocket_fragment_position::first) && !deflater_->reset()) {
        return false;
    }
    auto* const codec = acquire_codec(deflater_, options_.deflater_.compression_level_, websocket_deflate_zlib_window_bits(options_.send_.window_bits_), options_.deflater_.mem_level_, websocket_deflate_zlib_strategy(options_.send_.window_bits_));
    return codec != nullptr && websocket_deflate_message(*codec, input, out, whole || position == websocket_fragment_position::last);
}

websocket_inflate_status websocket_deflate::decompress(std::string_view input, std::string& out, protocol_byte_limit message_limit, websocket_receive_storage& storage) {
    if (!options_.receive_.context_takeover_ && options_.shared_ != nullptr) {
        // The shared inflater has a 15-bit window, which also inflates
        // every smaller negotiated window.
        return inflate_shared_message(options_.shared_->inflater_, websocket_deflate_codecs::max_window_bits, input, out, message_limit, &storage);
    }
    if (inflater_ && !options_.receive_.context_takeover_ && !inflater_->reset()) {
        return websocket_inflate_status::error;
    }
    auto* const codec = acquire_codec(inflater_, -options_.receive_.window_bits_);
    return codec == nullptr ? websocket_inflate_status::error : websocket_inflate_message(*codec, input, out, message_limit, &storage);
}

byte_view websocket_deflate::save_compression_history(std::span<std::byte, max_history_bytes> storage) {
    uInt size = 0;
    if (deflateGetDictionary(&deflater_->native(), reinterpret_cast<Bytef*>(storage.data()), &size) != Z_OK) {
        throw std::runtime_error("failed to read WebSocket compression history");
    }
    return storage.first(size);
}

bool websocket_deflate::restore_compression(byte_view history) noexcept {
    // A sync flush ends at a byte boundary, so the next block may start
    // from the restored dictionary in a fresh raw DEFLATE stream.
    return deflater_ == nullptr || (deflater_->reset() && (history.empty() || deflateSetDictionary(&deflater_->native(), reinterpret_cast<const Bytef*>(history.data()), static_cast<uInt>(history.size())) == Z_OK));
}

}  // namespace ruvia::detail

namespace ruvia {

websocket_deflate_codecs::websocket_deflate_codecs() noexcept = default;
websocket_deflate_codecs::~websocket_deflate_codecs() = default;

bool websocket_deflate_codecs::deflate_message(std::string_view payload, std::string& out, websocket_deflate_message_options options) {
    const auto compression_level = options.compression_level_;
    const auto window_bits = options.window_bits_;
    if (window_bits < min_window_bits || window_bits > max_window_bits) {
        throw std::invalid_argument("invalid WebSocket DEFLATE window");
    }
    if (compression_level < 0 || compression_level >= compression_levels) {
        throw std::invalid_argument("WebSocket compression level must be between 0 and 9");
    }
    auto& slot = deflaters_[static_cast<std::size_t>((window_bits - min_window_bits) * compression_levels + compression_level)];
    auto* codec = detail::acquire_codec(slot, compression_level, detail::websocket_deflate_zlib_window_bits(window_bits), detail::zlib_default_mem_level, detail::websocket_deflate_zlib_strategy(window_bits));
    if (codec == nullptr) {
        return false;
    }
    const detail::codec_reset_guard reset_guard(slot);
    return detail::websocket_deflate_message(*codec, payload, out);
}

websocket_inflate_status websocket_deflate_codecs::inflate_message(std::string_view payload, std::string& out, protocol_byte_limit message_limit) {
    return detail::inflate_shared_message(inflater_, max_window_bits, payload, out, message_limit, nullptr);
}

}  // namespace ruvia
