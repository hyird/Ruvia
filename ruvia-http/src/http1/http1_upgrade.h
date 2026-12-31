#pragma once

#include <string_view>

#include "fields/http_capsule_fields.h"
#include "message/http_connection_fields.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http_header_views.h"
#include "websocket/websocket_negotiation.h"

namespace ruvia::detail {

// Classify the actual selection, not just the set of protocols offered.
// MASQUE has its own stricter handshake; WebSocket is not a capsule stream.
struct http1_upgrade_kinds final {
    std::string_view masque_{};
    bool custom_{false};

    void observe(const http_upgrade_protocol& protocol) noexcept {
        if (const auto masque = http1_masque_upgrade_name(protocol); !masque.empty()) {
            masque_ = masque;
        } else if (!is_websocket_upgrade_protocol(protocol)) {
            custom_ = true;
        }
    }

    [[nodiscard]] bool valid_capsule_switch(http1_upgrade_request_fields request, const http_header_range_view& response) const noexcept {
        // Either side can provide the first indication (RFC 9297 §§3.2, 3.4).
        if (!custom_ || (!request.indicates_capsules_ && !indicates_capsules(response))) {
            return true;
        }
        return !request.has_content_fields_ && !has_capsule_content_fields(response);
    }
};

}  // namespace ruvia::detail
