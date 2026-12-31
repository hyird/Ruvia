#include "websocket/websocket_deflate.h"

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

#include "coding/http_compression_codec.h"
#include "fields/http_field_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_protocol.h"
#include "ruvia/websocket_protocol.h"

namespace ruvia {

struct websocket_deflate_codecs::impl_type final {
    static constexpr int min_window_bits = detail::websocket_deflate::min_window_bits;
    static constexpr int max_window_bits = detail::websocket_deflate::max_window_bits;
    static constexpr int compression_levels = 10;

    [[nodiscard]] std::unique_ptr<detail::zlib_deflate_stream>& deflater_slot(websocket_deflate_message_options config) noexcept {
        const auto index = (config.window_bits_ - min_window_bits) * compression_levels + config.compression_level_;
        return deflaters_[static_cast<std::size_t>(index)];
    }

    std::array<std::unique_ptr<detail::zlib_deflate_stream>, static_cast<std::size_t>((max_window_bits - min_window_bits + 1) * compression_levels)> deflaters_{};
    std::unique_ptr<detail::zlib_inflate_stream> inflater_;
};

websocket_deflate_codecs::impl_type& websocket_deflate_codecs::ensure_impl() {
    if (!impl_) {
        impl_ = std::make_unique<impl_type>();
    }
    return *impl_;
}

}  // namespace ruvia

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

// RFC 7692 §7.2.1: remove the sync marker only at the end of the message.
// Earlier blocks are already in out; the returned tail still borrows scratch.
[[nodiscard]] std::optional<std::string_view> websocket_deflate_message(zlib_deflate_stream& deflater, std::string_view input, std::string& out, websocket_deflate::output_block& scratch, bool message_end) {
    const auto start = out.size();
    auto [status, tail] = deflater.encode(input, out, scratch, Z_SYNC_FLUSH);
    if (status != zlib_encode_status::complete) {
        return std::nullopt;
    }
    if (message_end) {
        constexpr std::size_t marker_bytes = 4;
        if (tail.size() >= marker_bytes) {
            tail.remove_suffix(marker_bytes);
        } else if (out.size() != start) {
            // The marker straddles two output blocks.
            out.resize(out.size() - (marker_bytes - tail.size()));
            tail = {};
        }
        if (tail.empty() && out.size() == start) {
            // A repeated empty flush can produce no bytes at all.
            return std::string_view("\0", 1);
        }
    }
    return tail;
}

// One inflate pass over input; the message limit covers everything appended
// to `out` since `start`. A null `storage` grows `out` uncharged.
[[nodiscard]] inline websocket_inflate_status websocket_inflate_chunk(zlib_inflate_stream& inflater, std::string_view input, std::string& out, std::size_t start, protocol_byte_limit message_limit, websocket_receive_storage* storage) {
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
        // Z_BLOCK stops before zlib discards the padding of a final block.
        const int status = inflate(&stream, Z_BLOCK);
        if (status != Z_OK && status != Z_BUF_ERROR) {
            inflater.rethrow_allocation_failure();
            return websocket_inflate_status::error;
        }
        const auto produced = buffer.size() - stream.avail_out;
        if (message_limit.addition_exceeds(out.size() - start, produced)) {
            return websocket_inflate_status::too_large;
        }
        if (storage != nullptr && !storage->reserve(out, out.size() + produced)) {
            return websocket_inflate_status::too_large;
        }
        out.append(buffer.data(), produced);
        // At a Z_BLOCK boundary data_type reports fewer than eight unused
        // bits, in the high part of the last input octet (RFC 1951 §3.1.1).
        constexpr int block_boundary = 128;
        constexpr int final_block = 64;
        const bool at_boundary = (stream.data_type & block_boundary) != 0;
        if (at_boundary) {
            const auto unused = stream.data_type & 7;
            if ((stream.data_type & final_block) != 0) {
                // RFC 7692 §7.2.1: only BFINAL=1 needs zero padding.
                // The next stream still shares this LZ77 window.
                if ((unused != 0 && (stream.next_in[-1] >> (8 - unused)) != 0) || inflateResetKeep(&stream) != Z_OK) {
                    return websocket_inflate_status::error;
                }
            } else if (unused >= 3) {
                // The next block header may already be buffered, including
                // the final stored-block header just before the stripped LEN.
                continue;
            }
        }
        if (stream.avail_out != 0 && stream.avail_in == 0 && supplied == input.size()) {
            break;
        }
        if (!at_boundary && produced == 0 && stream.avail_in == before_input && !(stream.avail_in == 0 && supplied < input.size())) {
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
    if (const auto result_value = websocket_inflate_chunk(inflater, input, out, start, message_limit, storage); result_value != websocket_inflate_status::ok) {
        return result_value;
    }
    // RFC 7692 §7.2.1 removes only LEN/NLEN of an empty stored block.
    // Checking the boundary after restoring them would also accept a
    // truncated block that consumes the marker as application data.
    if (inflateSyncPoint(&inflater.native()) != 1) {
        return websocket_inflate_status::error;
    }
    return websocket_inflate_chunk(inflater, {reinterpret_cast<const char*>(flush_marker.data()), flush_marker.size()}, out, start, message_limit, storage);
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

std::optional<std::string_view> websocket_deflate::compress(std::string_view input, websocket_fragment_position position, output_block& scratch, std::string& spill) {
    const bool whole = position == websocket_fragment_position::whole;
    const bool first = whole || position == websocket_fragment_position::first;
    const bool final = whole || position == websocket_fragment_position::last;
    const auto window = options_.send_.window_bits_;
    const auto level = options_.deflater_.compression_level_;
    const bool shared = !options_.send_.context_takeover_ && options_.shared_;
    if (first && !options_.send_.context_takeover_) {
        if (shared) {
            deflater_ = std::move(options_.shared_->ensure_impl().deflater_slot({.compression_level_ = level, .window_bits_ = window}));
        } else if (deflater_ && !deflater_->reset()) {
            // A private stream is reset only on reuse. Discard a failed
            // reset before acquiring a fresh stream with an empty dictionary.
            deflater_.reset();
        }
    }
    auto* const codec = acquire_codec(deflater_, level, websocket_deflate_zlib_window_bits(window), shared ? zlib_default_mem_level : options_.deflater_.mem_level_, websocket_deflate_zlib_strategy(window));
    if (!codec) {
        return std::nullopt;
    }
    const auto tail = websocket_deflate_message(*codec, input, spill, scratch, final);
    if (!tail || (whole && saturating_add(spill.size(), tail->size()) >= input.size())) {
        return std::nullopt;
    }
    if (final && shared) {
        (void)reset_deflater({});
    }
    if (spill.empty()) {
        return tail;
    }
    if (!tail->empty()) {
        spill.append(*tail);
    }
    return std::string_view(spill);
}

websocket_inflate_status websocket_deflate::decompress(std::string_view input, std::string& out, protocol_byte_limit message_limit, websocket_receive_storage& storage) {
    if (!options_.receive_.context_takeover_ && options_.shared_ != nullptr) {
        // The shared inflater has a 15-bit window, which also inflates
        // every smaller negotiated window.
        return inflate_shared_message(options_.shared_->ensure_impl().inflater_, max_window_bits, input, out, message_limit, &storage);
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

bool websocket_deflate::reset_deflater(byte_view history) noexcept {
    if (!deflater_) {
        return true;
    }
    if (!options_.send_.context_takeover_) {
        if (options_.shared_ && options_.shared_->impl_) {
            // Another connection may have filled the slot between fragments.
            auto& idle = options_.shared_->impl_->deflater_slot({.compression_level_ = options_.deflater_.compression_level_, .window_bits_ = options_.send_.window_bits_});
            if (!idle && deflater_->reset()) {
                idle = std::move(deflater_);
            } else {
                deflater_.reset();
            }
        }
        return true;
    }
    // A sync flush ends at a byte boundary, so the next block may start
    // from the restored dictionary in a fresh raw DEFLATE stream.
    return deflater_->reset() && (history.empty() || deflateSetDictionary(&deflater_->native(), reinterpret_cast<const Bytef*>(history.data()), static_cast<uInt>(history.size())) == Z_OK);
}

}  // namespace ruvia::detail

namespace ruvia {

websocket_deflate_codecs::websocket_deflate_codecs() noexcept = default;
websocket_deflate_codecs::~websocket_deflate_codecs() = default;

bool websocket_deflate_codecs::deflate_message(std::string_view payload, std::string& out, websocket_deflate_message_options options) {
    const auto compression_level = options.compression_level_;
    const auto window_bits = options.window_bits_;
    if (window_bits < impl_type::min_window_bits || window_bits > impl_type::max_window_bits) {
        throw std::invalid_argument("invalid WebSocket DEFLATE window");
    }
    if (compression_level < 0 || compression_level >= impl_type::compression_levels) {
        throw std::invalid_argument("WebSocket compression level must be between 0 and 9");
    }
    auto& slot = ensure_impl().deflater_slot(options);
    auto* codec = detail::acquire_codec(slot, compression_level, detail::websocket_deflate_zlib_window_bits(window_bits), detail::zlib_default_mem_level, detail::websocket_deflate_zlib_strategy(window_bits));
    if (codec == nullptr) {
        return false;
    }
    const detail::codec_reset_guard reset_guard(slot);
    std::optional<std::string> owned_input;
    if (detail::http_text_aliases_string(payload, out)) {
        payload = owned_input.emplace(payload);
    }
    detail::websocket_deflate::output_block scratch;
    const auto tail = detail::websocket_deflate_message(*codec, payload, out, scratch, true);
    if (!tail) {
        return false;
    }
    if (!tail->empty()) {
        out.append(*tail);
    }
    return true;
}

websocket_inflate_status websocket_deflate_codecs::inflate_message(std::string_view payload, std::string& out, protocol_byte_limit message_limit) {
    return detail::inflate_shared_message(ensure_impl().inflater_, impl_type::max_window_bits, payload, out, message_limit, nullptr);
}

}  // namespace ruvia
