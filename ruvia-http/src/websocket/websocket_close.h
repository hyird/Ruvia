#pragma once

#include <cstdint>

#include "ruvia/websocket_protocol.h"

namespace ruvia::detail {

// RFC 6455 §7.4.1: only the client can report a missing extension.
[[nodiscard]] constexpr bool can_send_websocket_close_code(websocket_protocol_role role, std::uint16_t code) noexcept {
    return role != websocket_protocol_role::server || code != 1010;
}

}  // namespace ruvia::detail
