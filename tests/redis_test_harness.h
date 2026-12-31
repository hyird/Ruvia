#pragma once

#include <utility>

#include "backend_harness_common.h"
#ifdef RUVIA_ENABLE_REDIS
#include "db_mock_peer.h"
#include "ruvia/redis_client.h"
#include "ruvia/redis_executor.h"
#endif

namespace ruvia::test {

#ifdef RUVIA_ENABLE_REDIS
template <typename callback_type>
inline void with_connected_redis_client(event_loop_attachment& attachment, redis_config config, callback_type&& callback) {
    backend_startup_peer peer(backend_startup_peer::protocol::redis, false);
    config.host_ = "127.0.0.1";
    config.port_ = peer.port();
    config.pool_size_per_worker_ = 1;
    config.tls_ = {.mode_ = client_tls_mode::disabled};
    redis_client client(attachment.loop(), config);
    drive_backend_client(attachment, client, std::forward<callback_type>(callback));
}
#endif

}  // namespace ruvia::test
