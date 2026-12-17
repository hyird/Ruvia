#pragma once

#include <string>

#include "ruvia/http_client_types.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/task.h"

namespace request_stream_test {

// Echoes the tunnel until the peer ends its direction, then ends its own.
inline ruvia::task<void> echo_tunnel(ruvia::http_tunnel& tunnel) {
    while (auto chunk = co_await tunnel.read()) {
        co_await tunnel.write(*chunk);
    }
    co_await tunnel.finish();
}

struct client_target final {
    std::string base_url_;
    ruvia::http_client_versions versions_;
    ruvia::http_protocol_version version_;
    std::string label_;
};

}  // namespace request_stream_test
