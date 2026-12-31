#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "ruvia/client_transport_config.h"
#include "ruvia/ip_address.h"
#include "ruvia/redis_config.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_capability.h"
#include "transport/tls/client_tls.h"

namespace ruvia::detail {

struct redis_config_storage final {
    explicit redis_config_storage(const redis_config& config);

    std::string host_;
    port_number port_;
    std::string username_;
    std::string password_;
    client_tls_config_storage tls_;
    std::uint32_t database_;
    std::size_t pool_size_per_worker_;
    std::size_t blocking_pool_size_per_worker_;
    std::optional<timeout_duration> connect_timeout_;
    std::optional<timeout_duration> command_timeout_;
    std::optional<timeout_duration> acquire_timeout_;
    std::optional<std::size_t> max_reply_bytes_;
    std::size_t max_array_depth_;
    client_tcp_config tcp_;
    std::optional<timeout_duration> subscription_ping_interval_;
    std::optional<redis_protocol_version> protocol_version_;
};

using redis_definition_type = named_capability_definition<redis_config_storage>;

}  // namespace ruvia::detail
