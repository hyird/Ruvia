#pragma once

#include "transport/tcp/client_tcp_transport.h"

namespace ruvia::detail {

// Protocol-neutral internal entitlement allowing a peer capability provider
// retained during dependent drain (such as a cache store invalidating
// committed writes on shutdown) to perform bounded reconnect DNS lookups after
// ordinary worker admission closes.
struct client_transport_retained_io_access final {
    static void enable_during_shutdown(client_tcp_transport& transport) noexcept {
        transport.retain_dns_during_shutdown();
    }
};

}  // namespace ruvia::detail
