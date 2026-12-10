#pragma once

#if defined(RUVIA_ENABLE_HTTP3)

#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <system_error>

#include <asio/error.hpp>
#include <asio/ip/udp.hpp>
#include <ngtcp2/ngtcp2.h>

#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/byte_view.h"
#include "ruvia/event_loop.h"
#include "ruvia/http3_quic_connection.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

inline constexpr std::size_t http3_max_udp_payload_bytes = 65527;

[[nodiscard]] inline bool http3_ignorable_receive_error(const std::error_code& error) noexcept {
#if defined(_WIN32)
    if (error.category() == asio::error::get_system_category()) {
        switch (error.value()) {
            case ERROR_PORT_UNREACHABLE:
            case ERROR_HOST_UNREACHABLE:
            case ERROR_NETWORK_UNREACHABLE:
            case ERROR_CONNECTION_REFUSED:
            case ERROR_NETNAME_DELETED:
            case ERROR_MORE_DATA:
            case WSAENETRESET:
                return true;
            default:
                break;
        }
    }
#endif
    return error == asio::error::connection_refused || error == asio::error::connection_reset || error == asio::error::message_size || error == asio::error::network_unreachable || error == asio::error::host_unreachable;
}

struct worker_turn final {
    explicit worker_turn(const worker_ref& worker_value) noexcept :
        worker_(worker_value) {}
    worker_turn(worker_ref&&) = delete;
    const worker_turn* operator&() const = delete;
    worker_turn* operator&() = delete;

    [[nodiscard]] bool await_ready() const noexcept {
        return false;
    }
    void await_suspend(std::coroutine_handle<> continuation) const noexcept {
        worker_.defer_resume(continuation);
    }
    void await_resume() const noexcept {}

    const worker_ref& worker_;
};

[[nodiscard]] inline quic_timestamp http3_quic_now() noexcept {
    return static_cast<quic_timestamp>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

[[nodiscard]] inline ngtcp2_duration http3_ngtcp2_duration(timeout_duration value) noexcept {
    using native_duration = std::chrono::duration<ngtcp2_duration, std::nano>;
    return saturating_tick_cast<native_duration>(value.value()).count();
}

[[nodiscard]] inline std::chrono::nanoseconds http3_quic_duration(timeout_duration value) noexcept {
    return saturating_duration_cast<std::chrono::nanoseconds>((std::max)(value.value(), std::chrono::steady_clock::duration::zero()));
}

[[nodiscard]] inline std::chrono::steady_clock::time_point http3_quic_steady_time(quic_timestamp timestamp) noexcept {
    using nanoseconds = std::chrono::nanoseconds;
    if (timestamp >= static_cast<quic_timestamp>((nanoseconds::max)().count())) {
        return (std::chrono::steady_clock::time_point::max)();
    }
    return std::chrono::steady_clock::time_point(saturating_duration_cast(nanoseconds(static_cast<nanoseconds::rep>(timestamp))));
}

[[nodiscard]] inline quic_cid to_quic_cid(const ngtcp2_cid& cid) noexcept {
    return quic_cid::try_from_value(byte_view(reinterpret_cast<const std::byte*>(cid.data), cid.datalen)).value_or(quic_cid{});
}

[[nodiscard]] inline http3_quic_path make_quic_path(const asio::ip::udp::endpoint& local, const asio::ip::udp::endpoint& remote, std::uintptr_t user_data = 0) noexcept {
    return {
        .local_ = to_ip_endpoint(local),
        .remote_ = to_ip_endpoint(remote),
        .user_data_ = user_data,
    };
}

}  // namespace ruvia::detail

#endif
