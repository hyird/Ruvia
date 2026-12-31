#pragma once

#ifdef RUVIA_ENABLE_REDIS

#include <memory>
#include <string>

#include "ruvia/session.h"

namespace ruvia {

class redis_executor;

struct redis_session_store_config final {
    std::string key_prefix_{"sess:"};
};

// Creates the built-in Redis-backed session_store borrowing `redis` on its
// owning worker. `key_prefix` must not be empty.
[[nodiscard]] std::shared_ptr<session_store> make_redis_session_store(const redis_executor& redis, std::string key_prefix = "sess:");

// Creates a session_store_resolver backed by the worker's installed Redis
// capability (`redis_alias`). Plugs directly into `session_middleware` and
// `run_session`. Both `redis_alias` and `config.key_prefix_` must not be empty.
[[nodiscard]] session_store_resolver redis_session_store_resolver(std::string redis_alias = "default", redis_session_store_config config = {});

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
