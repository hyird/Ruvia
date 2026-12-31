#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "ruvia/http3_connection.h"

namespace ruvia::detail {

inline constexpr std::uint64_t max_http3_stream_id = (std::uint64_t{1} << 62) - 1;

[[nodiscard]] constexpr std::optional<std::int64_t> try_http3_stream_id(http_stream_id stream_id) noexcept {
    if (stream_id > max_http3_stream_id) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(stream_id);
}

// Construction-only view. QUIC supplies its actual bidirectional stream
// credit; a standalone server uses the configured concurrency limit.
struct http3_engine_options final {
    explicit http3_engine_options(const http3_client_options& options) noexcept :
        http3_engine_options(options.settings_, options.observers_) {}

    http3_engine_options(const http3_settings& settings, const http3_observers& observers) noexcept :
        role_(http_connection_role::client),
        settings_(settings),
        observers_(observers) {}

    http3_engine_options(const http3_server_options& options, std::uint64_t initial_client_stream_limit) noexcept :
        role_(http_connection_role::server),
        settings_(options.settings_),
        observers_(options.observers_),
        enable_connect_protocol_(options.enable_connect_protocol_),
        origins_(options.origins_.view()),
        initial_client_stream_limit_(initial_client_stream_limit) {}

    http_connection_role role_;
    const http3_settings& settings_;
    const http3_observers& observers_;
    bool enable_connect_protocol_{false};
    std::span<const std::string_view> origins_{};
    std::uint64_t initial_client_stream_limit_{0};
};

}  // namespace ruvia::detail
