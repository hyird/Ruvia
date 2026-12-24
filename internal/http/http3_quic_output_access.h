#pragma once

#if defined(RUVIA_ENABLE_HTTP3)

#include <cstddef>
#include <optional>
#include <span>

#include "ruvia/http3_quic_connection.h"

namespace ruvia::detail {

// One packet can reject closed streams before accepting new bytes from at
// most one stream. FIN means the entire final offer (possibly empty) fit.
// The UDP owner completes that write only after handing off the packet.
struct http3_quic_output_access final {
    struct packet_write final {
        void* context_;
        void (*rejected_)(void*, http_stream_id) noexcept;
        std::optional<http_stream_id> stream_{};
        // Newly accepted DATA payload only, never framing or retransmission.
        std::size_t data_bytes_{};
        bool fin_{};
    };

    [[nodiscard]] static http3_quic_datagram_result next_datagram(http3_quic_connection& connection, std::span<std::byte> buffer, quic_timestamp timestamp, packet_write* write);
};

}  // namespace ruvia::detail

#endif
