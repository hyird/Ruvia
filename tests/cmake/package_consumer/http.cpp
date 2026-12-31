#include <array>
#ifdef RUVIA_ENABLE_HTTP3
#include <cstddef>
#include <vector>
#endif
#ifdef RUVIA_ENABLE_HTTP2
#include <string>
#endif
#include <string_view>

#ifdef RUVIA_ENABLE_HTTP2
#include "ruvia/http2_connection.h"
#endif
#ifdef RUVIA_ENABLE_HTTP3
#include "ruvia/http3_connection.h"
#endif
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"

int main() {
    constexpr std::string_view message = "hello from an installed HTTP consumer";
    constexpr std::array codings{ruvia::http_content_coding::gzip, ruvia::http_content_coding::brotli, ruvia::http_content_coding::zstd};
    for (const auto coding : codings) {
        const auto encoded = ruvia::encode_http_content(coding, message);
        if (!encoded) {
            return 1;
        }
        const auto decoded = ruvia::decode_http_content(coding, *encoded);
        if (!decoded || *decoded != message) {
            return 1;
        }
    }

#ifdef RUVIA_ENABLE_HTTP2
    auto client = ruvia::http2_connection::client({});
    auto server = ruvia::http2_connection::server({});
    std::string wire;
    (void)client.drain_output_batch(65536, wire);
    if (server.feed(wire) != ruvia::http2_feed_status::accepted) {
        return 2;
    }
#endif

#ifdef RUVIA_ENABLE_HTTP3
    auto h3_client = ruvia::http3_connection::client({});
    auto h3_server = ruvia::http3_connection::server({});
    if (h3_client.bind_control_streams(2, 6, 10) != ruvia::http3_transport_status::accepted || h3_server.bind_control_streams(3, 7, 11) != ruvia::http3_transport_status::accepted) {
        return 3;
    }
    if (h3_client.submit_request_head(0, {.authority_ = "example.test", .target_ = "/"}) != ruvia::http_submit_status::accepted) {
        return 4;
    }
    std::vector<std::byte> chunk;
    ruvia::http3_stream_output out;
    while (h3_client.peek_output(16384, out).status_ == ruvia::http3_transport_status::accepted) {
        chunk.clear();
        for (std::size_t i = 0; i < out.buffer_count_; ++i) {
            chunk.insert(chunk.end(), out.buffers_[i].begin(), out.buffers_[i].end());
        }
        if (h3_client.commit_output(out.stream_id_, out.byte_size()) != ruvia::http3_transport_status::accepted) {
            return 5;
        }
        if (h3_server.read_stream(out.stream_id_, chunk, out.fin_ ? ruvia::http_stream_end::end_stream : ruvia::http_stream_end::keep_open, 1).status_ != ruvia::http3_transport_status::accepted) {
            return 6;
        }
        while (h3_server.next_event().has_value()) {
        }
    }
#endif
    return 0;
}
