#pragma once

#include <chrono>
#include <optional>

#include <ngtcp2/ngtcp2.h>

#include "ruvia/quic_types.h"
#include "transport/quic/http3_quic_connection.h"

namespace ruvia::detail {

[[nodiscard]] ngtcp2_cid to_native_quic_cid(const quic_cid& cid) noexcept;
[[nodiscard]] quic_cid from_native_quic_cid(const ngtcp2_cid& cid) noexcept;
[[nodiscard]] ngtcp2_duration to_native_quic_timeout(std::optional<std::chrono::nanoseconds> value, ngtcp2_duration disabled_value);

void encode_native_quic_path(const http3_quic_path& path, ngtcp2_path_storage& output) noexcept;
[[nodiscard]] http3_quic_path decode_native_quic_path(const ngtcp2_path& path) noexcept;

}  // namespace ruvia::detail
