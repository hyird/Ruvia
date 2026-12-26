#include "content_decoding_fixture.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <limits>
#include <new>
#include <stdexcept>
#include <utility>

#include <brotli/encode.h>
#include <zlib.h>
#include <zstd.h>

#include "ruvia/http1_server_response.h"

namespace ruvia::test {

std::string deflate_test_bytes(std::string_view wire_bytes, int window_bits) {
    if (!std::in_range<uInt>(wire_bytes.size())) {
        throw std::length_error("test input exceeds zlib's single-buffer limit");
    }
    z_stream stream{};
    const auto initialized = deflateInit2(&stream, Z_BEST_COMPRESSION, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY);
    if (initialized == Z_MEM_ERROR) {
        throw std::bad_alloc();
    }
    if (initialized != Z_OK) {
        throw std::runtime_error("cannot initialize test compressor");
    }
    struct end_stream final {
        z_stream& stream_;
        ~end_stream() {
            (void)deflateEnd(&stream_);
        }
    } guard{stream};
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(wire_bytes.data()));
    stream.avail_in = static_cast<uInt>(wire_bytes.size());
    std::string out;
    std::array<char, 16384> buffer;
    for (;;) {
        stream.next_out = reinterpret_cast<Bytef*>(buffer.data());
        stream.avail_out = static_cast<uInt>(buffer.size());
        const auto status = deflate(&stream, Z_FINISH);
        if (status != Z_OK && status != Z_STREAM_END) {
            throw std::runtime_error("cannot compress test input");
        }
        out.append(buffer.data(), buffer.size() - stream.avail_out);
        if (status == Z_STREAM_END) {
            return out;
        }
    }
}

std::string zlib_deflate_compress(std::string_view wire_bytes) {
    return deflate_test_bytes(wire_bytes, 15);
}

std::string gzip_compress(std::string_view wire_bytes) {
    return deflate_test_bytes(wire_bytes, 15 + 16);
}

transfer_decode_observation append_transfer_decoded(http_transfer_coding_stack_decoder& decoder, std::string_view input, std::string& output) {
    std::array<char, std::size_t{8} * 1024> window{};
    for (;;) {
        const auto result_value = decoder.decode(input, window);
        input.remove_prefix((std::min)(input.size(), result_value.consumed_bytes()));
        if (const auto* decoded_value = result_value.get_if<ruvia::decode_output>()) {
            output.append(decoded_value->text());
            continue;
        }
        if (const auto* failure = result_value.get_if<ruvia::http_transfer_coding_decode_failure>()) {
            return {true, ruvia::make_http_protocol_error(failure->error(), ruvia::http_coding_field::transfer_encoding)};
        }
        return {};
    }
}

std::string brotli_compress(std::string_view wire_bytes) {
    std::size_t bound = BrotliEncoderMaxCompressedSize(wire_bytes.size());
    if (bound == 0) {
        bound = wire_bytes.size() + 1024;
    }
    std::string out(bound, '\0');
    std::size_t out_size = bound;
    if (BrotliEncoderCompress(BROTLI_DEFAULT_QUALITY, BROTLI_DEFAULT_WINDOW, BROTLI_DEFAULT_MODE, wire_bytes.size(), reinterpret_cast<const std::uint8_t*>(wire_bytes.data()), &out_size, reinterpret_cast<std::uint8_t*>(out.data())) != BROTLI_TRUE) {
        return {};
    }
    out.resize(out_size);
    return out;
}

std::string zstd_compress(std::string_view wire_bytes) {
    const std::size_t bound = ZSTD_compressBound(wire_bytes.size());
    std::string out(bound, '\0');
    const std::size_t size = ZSTD_compress(out.data(), bound, wire_bytes.data(), wire_bytes.size(), 3);
    if (ZSTD_isError(size)) {
        return {};
    }
    out.resize(size);
    return out;
}

std::string zstd_compress_with_window(std::string_view wire_bytes, int window_log) {
    auto* context_value = ZSTD_createCCtx();
    if (context_value == nullptr) {
        return {};
    }
    struct guard final {
        ZSTD_CCtx* context_;
        ~guard() {
            ZSTD_freeCCtx(context_);
        }
    } guard_value{context_value};
    if (ZSTD_isError(ZSTD_CCtx_setParameter(context_value, ZSTD_c_windowLog, window_log)) != 0 || ZSTD_isError(ZSTD_CCtx_setParameter(context_value, ZSTD_c_contentSizeFlag, 0)) != 0) {
        return {};
    }
    std::string output(ZSTD_compressBound(wire_bytes.size()), '\0');
    const auto size = ZSTD_compress2(context_value, output.data(), output.size(), wire_bytes.data(), wire_bytes.size());
    if (ZSTD_isError(size) != 0) {
        return {};
    }
    output.resize(size);
    return output;
}

std::string decoded(http_content_coding coding, std::string_view input, std::size_t max_bytes) {
    auto result_value = decode_http_content(std::array{coding}, input, {.max_decoded_bytes_ = max_bytes});
    if (!result_value) {
        throw std::runtime_error("test content decode failed");
    }
    return std::move(*result_value);
}

http_content_decode_error decode_error(http_content_coding coding, std::string_view input, std::size_t max_bytes) {
    const auto result_value = decode_http_content(std::array{coding}, input, {.max_decoded_bytes_ = max_bytes});
    if (result_value) {
        throw std::runtime_error("test content decode unexpectedly succeeded");
    }
    return result_value.error();
}

std::string chunked(std::string_view body) {
    std::array<char, 2 * sizeof(std::size_t)> size{};
    const auto [end, ec] = std::to_chars(size.data(), size.data() + size.size(), body.size(), 16);
    if (ec != std::errc{}) {
        return {};
    }
    std::string wire(size.data(), end);
    wire.append("\r\n");
    wire.append(body);
    wire.append("\r\n0\r\n\r\n");
    return wire;
}

std::optional<std::string> zstd_round_trip(std::string_view plain, std::size_t truncate_by) {
    const std::size_t bound = ZSTD_compressBound(plain.size());
    std::string compressed(bound, '\0');
    const std::size_t written = ZSTD_compress(compressed.data(), compressed.size(), plain.data(), plain.size(), 3);
    if (ZSTD_isError(written) != 0 || written <= truncate_by) {
        return std::nullopt;
    }
    compressed.resize(written - truncate_by);

    auto result_value = ruvia::decode_http_content(std::array{http_content_coding::zstd}, compressed, {.max_decoded_bytes_ = ruvia::default_max_buffered_body_bytes});
    if (!result_value) {
        return std::nullopt;
    }
    return std::move(*result_value);
}

http1_request_message parse_http1_request_message(std::string_view buffer) {
    http1_request_message message;
    const auto head = message.state_.parse(buffer);
    if (const auto* failure = head.get_if<ruvia::http1_server_request_parse_failure>()) {
        message.head_error_ = failure->error();
    }
    if (!head.holds<ruvia::decode_complete>()) {
        return message;
    }
    const auto header_bytes = head.consumed_bytes();
    message.head_bytes_ = header_bytes;
    const auto& framing = message.state_.body_plan().framing();
    if (framing.kind() == ruvia::http1_framing_kind::known_length) {
        const auto content_length = static_cast<std::size_t>(framing.content_length());
        if (buffer.size() - header_bytes < content_length) {
            return message;
        }
        message.body_.assign(buffer.substr(header_bytes, content_length));
        message.message_bytes_ = header_bytes + content_length;
        return message;
    }
    if (framing.kind() != ruvia::http1_framing_kind::chunked) {
        message.message_bytes_ = header_bytes;
        return message;
    }
    http1_chunked_body_decoder decoder;
    auto consumed = header_bytes;
    for (;;) {
        const auto result_value = decoder.decode(buffer.substr(consumed));
        if (const auto* chunk = result_value.get_if<ruvia::decode_output>()) {
            message.body_.append(chunk->text());
            consumed += result_value.consumed_bytes();
            continue;
        }
        if (result_value.holds<ruvia::http1_chunk_decode_complete>()) {
            message.message_bytes_ = consumed + result_value.consumed_bytes();
        } else if (const auto* failure = result_value.get_if<ruvia::http1_chunk_decode_failure>()) {
            message.chunk_error_ = failure->error();
        }
        return message;
    }
}

http1_client_response_parser exchange_parser(http1_client_request_prepare_result prepared_result) {
    auto* prepared = std::get_if<ruvia::prepared_http1_client_request>(&prepared_result);
    if (prepared == nullptr) {
        throw std::runtime_error("test request could not be prepared");
    }
    return http1_client_response_parser(std::move(*prepared).take_exchange_state());
}

http1_client_response_parser exchange_parser(const ruvia::http_origin_view& origin, const ruvia::http_request_head_view& request, http1_client_request_wire_policy policy) {
    std::array<char, 2048> request_head;
    return exchange_parser(ruvia::prepare_http1_client_request(origin, request, request_head, policy));
}

http1_client_response_parse_result parse_wire(std::string_view method, std::string_view wire, http1_close_policy close_policy, std::span<const ruvia::http_header_view> request_headers) {
    const auto origin = ruvia::http_origin_view(ruvia::http_scheme::https, {.host_ = "example.test"});
    const http1_client_request_wire_policy policy{.close_policy_ = close_policy};
    if (method == "CONNECT") {
        std::array<char, 2048> request_head;
        auto parser = exchange_parser(ruvia::prepare_http1_client_request(origin, {.method_ = "CONNECT", .authority_ = "example.test:443", .headers_ = request_headers}, request_head, policy));
        return parser.parse(wire);
    }
    ruvia::http_request_head_view request;
    request.method_ = method;
    request.headers_ = request_headers;
    auto parser = exchange_parser(origin, request, policy);
    return parser.parse(wire);
}

http1_client_response_parse_result parse_result(std::string_view method, std::string_view header_section, http1_close_policy close_policy, std::span<const ruvia::http_header_view> request_headers) {
    std::string wire(header_section);
    wire.append("\r\n\r\n");
    return parse_wire(method, wire, close_policy, request_headers);
}

http1_parsed_client_response_head parse_head(std::string_view method, std::string_view header_section, http1_close_policy close_policy, std::span<const ruvia::http_header_view> request_headers) {
    auto result_value = parse_result(method, header_section, close_policy, request_headers);
    auto* parsed_value = result_value.get_if<http1_parsed_client_response_head>();
    if (parsed_value == nullptr) {
        throw std::runtime_error("test expected a parsed HTTP/1 response head");
    }
    return std::move(*parsed_value);
}

parsed_response parse_response(std::string_view method, std::string_view header_section) {
    auto head = parse_head(method, header_section);
    return parsed_response{std::move(head).take_head()};
}

bool parse_fails(std::string_view method, std::string_view header_section, http1_close_policy close_policy, std::span<const ruvia::http_header_view> request_headers) {
    const auto result_value = parse_result(method, header_section, close_policy, request_headers);
    return result_value.holds<ruvia::http1_client_response_parse_failure>();
}

const ruvia::http1_message_framing& require_framing(const ruvia::http1_client_response_plan& plan, ruvia::http1_framing_kind kind) {
    const auto* framing = plan.framing();
    if (framing == nullptr || framing->kind() != kind) {
        throw std::runtime_error("test expected another response framing");
    }
    return *framing;
}

const ruvia::http1_message_framing& require_known_length(const ruvia::http1_client_response_plan& plan) {
    return require_framing(plan, ruvia::http1_framing_kind::known_length);
}

const ruvia::http1_message_framing& require_chunked(const ruvia::http1_client_response_plan& plan) {
    return require_framing(plan, ruvia::http1_framing_kind::chunked);
}

const ruvia::http1_message_framing& require_close_delimited(const ruvia::http1_client_response_plan& plan) {
    return require_framing(plan, ruvia::http1_framing_kind::close_delimited);
}

const ruvia::http1_message_framing& require_without_content(const ruvia::http1_client_response_plan& plan) {
    return require_framing(plan, ruvia::http1_framing_kind::no_content);
}

http1_client_response_parse_error parse_failure_error(std::string_view method, std::string_view header_section, std::span<const ruvia::http_header_view> request_headers) {
    const auto result_value = parse_result(method, header_section, http1_close_policy::allow_reuse, request_headers);
    const auto* failure = result_value.get_if<ruvia::http1_client_response_parse_failure>();
    if (failure == nullptr) {
        throw std::runtime_error("test expected an HTTP/1 response parse failure");
    }
    return failure->error();
}

std::string multipart_boundary_content_type(std::string_view value) {
    std::string content_type("multipart/form-data; boundary=\"");
    for (const char byte : value) {
        if (byte == '"' || byte == '\\') {
            content_type.push_back('\\');
        }
        content_type.push_back(byte);
    }
    content_type.push_back('"');
    return content_type;
}

ruvia::multipart_boundary make_multipart_boundary(std::string_view value) {
    const auto parsed = ruvia::parse_multipart_boundary(multipart_boundary_content_type(value));
    if (parsed) {
        return *parsed;
    }
    throw std::invalid_argument("invalid test multipart boundary");
}

#if defined(RUVIA_ENABLE_HTTP2)

void drain_output(ruvia::http2_connection& connection, std::string& into) {
    into.clear();
    (void)connection.drain_output_batch((std::numeric_limits<std::size_t>::max)(), into);
}

std::string drain_output(ruvia::http2_connection& connection) {
    std::string batch;
    drain_output(connection, batch);
    return batch;
}

ruvia::http2_feed_status output_relay::feed(ruvia::http2_connection& from, ruvia::http2_connection& to) {
    return to.feed(retained_.emplace_back(drain_output(from)));
}

void output_relay::transfer(ruvia::http2_connection& from, ruvia::http2_connection& to) {
    const auto status = feed(from, to);
    if (status != ruvia::http2_feed_status::accepted) {
        throw std::runtime_error("HTTP/2 transfer failed, status " + std::to_string(static_cast<int>(status)));
    }
}

#endif

}  // namespace ruvia::test
