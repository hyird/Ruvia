#pragma once

#include <gtest/gtest.h>

#include "redis_test_harness.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/redis_client.h"
#include "ruvia/redis_executor.h"
#include "worker_task_fixture.h"

namespace redis_repository_core_tests {

template <typename exercise_type>
inline void with_live_redis_repository(exercise_type exercise) {
    const auto port = ruvia::test::backend_port("RUVIA_REDIS_REPOSITORY_PORT");
    if (!port) {
        GTEST_SKIP() << "Set RUVIA_REDIS_REPOSITORY_PORT to an isolated Redis with Search";
    }
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment worker(io);
    ruvia::redis_client client(worker.loop(), {.host_ = "127.0.0.1", .port_ = *port, .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1});
    ruvia::test::drive_backend_client(worker, client, exercise);
}

}  // namespace redis_repository_core_tests
