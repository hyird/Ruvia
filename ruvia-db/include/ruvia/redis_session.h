#pragma once

#include <memory>
#include <string>

#include "ruvia/session.h"

namespace ruvia {

class context;
class next;
class redis_executor;

struct redis_session_config final {
    std::string redis_alias_{"default"};
    std::string key_prefix_{"sess:"};
    session_config session_{};
};

// Creates the built-in Redis-backed session_store borrowing `redis` on its
// owning worker. `key_prefix` must not be empty.
[[nodiscard]] std::shared_ptr<session_store> make_redis_session_store(const redis_executor& redis, std::string key_prefix = "sess:");

// Server-side session middleware backed by the worker's Redis capability
// (`config.redis_alias_`). Suitable for RUVIA_CONTROLLER_GROUP, route
// modifiers, application::use<redis_session_middleware>(...), and
// router::use<redis_session_middleware>(...).
class redis_session_middleware final {
public:
    redis_session_middleware();
    explicit redis_session_middleware(const redis_session_config& config);

    redis_session_middleware(const redis_session_middleware&) = delete;
    redis_session_middleware& operator=(const redis_session_middleware&) = delete;
    redis_session_middleware(redis_session_middleware&&) = delete;
    redis_session_middleware& operator=(redis_session_middleware&&) = delete;

    task<void> invoke(context& c, next& next);

private:
    std::string redis_alias_;
    std::string key_prefix_;
    session_cookie_policy cookie_policy_;
};

}  // namespace ruvia
