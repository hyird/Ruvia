#include <stdexcept>
#include <utility>

#ifdef RUVIA_ENABLE_DATABASE
#include "ruvia/db_config.h"
#include "ruvia/db_executor.h"
#endif
#include "ruvia/worker_pool.h"
#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/redis_config.h"
#include "ruvia/redis_executor.h"
#endif
#include "ruvia/task.h"

#if !defined(RUVIA_ENABLE_MARIADB) && !defined(RUVIA_ENABLE_POSTGRESQL) && !defined(RUVIA_ENABLE_REDIS)
#error The installed DB target must enable at least one backend.
#endif

namespace {

template <typename client_type, typename config_type>
ruvia::task<bool> rejects_disconnected_executor(ruvia::event_loop_ref loop, config_type config) {
    client_type client(loop, config);
    bool rejected = false;
    try {
        (void)client.executor();
    } catch (const std::logic_error&) {
        rejected = true;
    }
    co_await client.shutdown();
    co_return rejected;
}

ruvia::task<int> check_backends(ruvia::event_loop_ref loop) {
#ifdef RUVIA_ENABLE_MARIADB
    if (!(co_await rejects_disconnected_executor<ruvia::db_client>(loop, ruvia::db_config{.driver_ = ruvia::db_driver::mariadb}))) {
        co_return 1;
    }
#endif
#ifdef RUVIA_ENABLE_POSTGRESQL
    if (!(co_await rejects_disconnected_executor<ruvia::db_client>(loop, ruvia::db_config{.driver_ = ruvia::db_driver::postgresql}))) {
        co_return 2;
    }
#endif
#ifdef RUVIA_ENABLE_REDIS
    if (!(co_await rejects_disconnected_executor<ruvia::redis_client>(loop, ruvia::redis_config{.pool_size_per_worker_ = 1}))) {
        co_return 3;
    }
#endif
    co_return 0;
}

}  // namespace

int main() {
    ruvia::worker_pool pool({.loop_count_ = 1, .blocking_pool_ = nullptr});
    pool.start();
    const auto loop = pool.loop(0);
    auto root = loop.submit(check_backends(loop)).take_value();
    root.wait();
    const auto result = std::move(root).take_value();
    pool.join();
    return result;
}
