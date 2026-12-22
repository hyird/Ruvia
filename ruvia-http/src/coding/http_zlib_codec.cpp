#include <algorithm>
#include <cstddef>
#include <limits>
#include <span>
#include <string>
#include <string_view>

#include <zlib.h>

#include "coding/http_compression_codec.h"
#include "multiplexed/http_c_library_memory.h"

namespace ruvia::detail {

namespace {

// zlib requests `items * size` bytes. Zero-sized and overflowing requests are
// refused with nullptr, which is how zlib expects allocation failure.
voidpf zlib_allocate(voidpf opaque, uInt items, uInt size) noexcept {
    if (items == 0 || size == 0) {
        return nullptr;
    }
    const auto item_bytes = static_cast<std::size_t>(items);
    const auto size_bytes = static_cast<std::size_t>(size);
    if (item_bytes > (std::numeric_limits<std::size_t>::max)() / size_bytes) {
        http_c_library_memory::record_overflow_failure(opaque);
        return nullptr;
    }
    return http_c_library_memory::allocate(item_bytes * size_bytes, opaque);
}

[[nodiscard]] z_stream make_zlib_stream(http_c_library_memory& allocation) noexcept {
    z_stream stream{};
    stream.zalloc = &zlib_allocate;
    stream.zfree = &http_c_library_memory::deallocate_opaque_first;
    stream.opaque = &allocation;
    return stream;
}

}  // namespace

zlib_inflate_stream::zlib_inflate_stream(int window_bits, std::size_t max_memory_bytes, http_codec_memory* memory) :
    allocation_(max_memory_bytes, max_memory_bytes != (std::numeric_limits<std::size_t>::max)(), memory),
    stream_(make_zlib_stream(allocation_)) {
    if (inflateInit2(&stream_, window_bits) != Z_OK) {
        allocation_.rethrow_if_failed();
    }
}

zlib_inflate_stream::~zlib_inflate_stream() {
    if (initialized()) {
        (void)inflateEnd(&stream_);
    }
}

bool zlib_inflate_stream::reset() noexcept {
    allocation_.clear_allocation_failure();
    return initialized() && inflateReset(&stream_) == Z_OK;
}

zlib_deflate_stream::zlib_deflate_stream(int level, int window_bits, int mem_level, int strategy, std::size_t max_memory_bytes, http_codec_memory* memory) :
    allocation_(max_memory_bytes, max_memory_bytes != (std::numeric_limits<std::size_t>::max)(), memory),
    stream_(make_zlib_stream(allocation_)) {
    if (deflateInit2(&stream_, level, Z_DEFLATED, window_bits, mem_level, strategy) != Z_OK) {
        allocation_.rethrow_if_failed();
    }
}

zlib_deflate_stream::~zlib_deflate_stream() {
    if (initialized()) {
        (void)deflateEnd(&stream_);
    }
}

bool zlib_deflate_stream::reset() noexcept {
    allocation_.clear_allocation_failure();
    return initialized() && deflateReset(&stream_) == Z_OK;
}

zlib_encode_result zlib_deflate_stream::encode(std::string_view input, std::string& output, std::span<char> scratch, int flush, std::size_t max_encoded_bytes) {
    if (output.size() > max_encoded_bytes) {
        return {zlib_encode_status::output_limit};
    }
    const zlib_borrow_scope borrow(stream_);
    std::size_t supplied = 0;
    for (;;) {
        zlib_refill_input(stream_, input, supplied);
        // The requested flush applies once the last input window is handed
        // over: after Z_FINISH zlib accepts no further input.
        const bool last_window = supplied == input.size();
        const int operation = last_window ? flush : Z_NO_FLUSH;
        // At the cap, a one-byte probe distinguishes "already complete" from
        // "more output pending" without letting a byte past the cap through.
        const auto room = max_encoded_bytes - output.size();
        const bool probing = room == 0;
        const auto writable = probing ? uInt{1} : static_cast<uInt>((std::min)({scratch.size(), room, static_cast<std::size_t>((std::numeric_limits<uInt>::max)())}));
        const auto before_input = stream_.avail_in;
        char empty_output = 0;
        stream_.next_out = reinterpret_cast<Bytef*>(non_null_char_data(scratch, empty_output));
        stream_.avail_out = writable;
        const int status = deflate(&stream_, operation);
        allocation_.rethrow_if_failed();
        const bool input_consumed = last_window && stream_.avail_in == 0;
        // Repeating a completed flush has no work left; zlib reports
        // Z_BUF_ERROR without invalidating the stream.
        if (status == Z_BUF_ERROR && operation != Z_FINISH && input_consumed) {
            return {zlib_encode_status::complete};
        }
        if (status != Z_OK && status != Z_STREAM_END) {
            return {zlib_encode_status::stream_error};
        }
        const auto produced = writable - stream_.avail_out;
        if (probing && produced != 0) {
            return {zlib_encode_status::output_limit};
        }
        if (status == Z_STREAM_END || (operation != Z_FINISH && input_consumed && stream_.avail_out != 0)) {
            return {zlib_encode_status::complete, {scratch.data(), produced}};
        }
        output.append(scratch.data(), produced);
        if (probing) {
            return {zlib_encode_status::output_limit};
        }
        if (produced == 0 && stream_.avail_in == before_input) {
            return {zlib_encode_status::no_progress};
        }
    }
}

}  // namespace ruvia::detail
