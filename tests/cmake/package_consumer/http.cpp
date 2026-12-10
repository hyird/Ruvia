#include <array>
#ifdef RUVIA_ENABLE_HTTP3
#include <cstddef>
#include <span>
#endif
#ifdef RUVIA_ENABLE_HTTP2
#include <string>
#endif
#include <string_view>

#ifdef RUVIA_ENABLE_HTTP3
#include "ruvia/byte_view.h"
#endif
#ifdef RUVIA_ENABLE_HTTP2
#include "ruvia/http2_hpack.h"
#endif
#ifdef RUVIA_ENABLE_HTTP3
#include "ruvia/http3_connection.h"
#include "ruvia/http3_quic_connection.h"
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
    std::string block;
    ruvia::hpack_encoder::encode_header(block, "x-smoke", "ready");
    ruvia::hpack_decoder decoder;
    bool matched = false;
    const auto result = decoder.decode(block, [&matched](std::string_view name, std::string_view value) {
        matched = name == "x-smoke" && value == "ready";
        return matched;
    });
    if (result != ruvia::hpack_decode_status::accepted || !matched) {
        return 2;
    }
#endif

#ifdef RUVIA_ENABLE_HTTP3
    auto http3 = ruvia::http3_connection::client({});
    if (http3.bind_control_streams(2, 6, 10) != ruvia::http3_transport_status::accepted) {
        return 3;
    }

    std::array<std::byte, 64> packet{};
    constexpr std::string_view destination = "destination";
    constexpr std::string_view source = "source";
    const auto written = ruvia::write_quic_version_negotiation_packet(packet, 0, ruvia::as_bytes(destination), ruvia::as_bytes(source), {ruvia::quic_version_v1});
    const auto packet_bytes = std::span<const std::byte>(packet).first(written);
    const auto header = ruvia::decode_quic_packet_version_cid(packet_bytes, 0);
    if (header.status_ == ruvia::quic_packet_version_status::invalid || header.version_ != 0 || ruvia::as_chars(header.dcid_) != destination || ruvia::as_chars(header.scid_) != source) {
        return 4;
    }
#endif
    return 0;
}
