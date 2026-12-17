#pragma once

#include <asio/io_context.hpp>
#include <gtest/gtest.h>

#include "redis_test_harness.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/redis_executor.h"
#include "worker_task_fixture.h"

namespace redis_repository_core_tests {

class redis_test_worker final {
public:
    explicit redis_test_worker(asio::io_context& io_context) :
        io_context_(io_context),
        attachment_(ruvia::event_loop_attachment(io_context)) {}

    redis_test_worker(const redis_test_worker&) = delete;
    redis_test_worker& operator=(const redis_test_worker&) = delete;

    ~redis_test_worker() {
        ruvia::test::retire_backend_attachment(attachment_);
    }

    [[nodiscard]] ruvia::event_loop_ref loop() const noexcept {
        return attachment_.loop();
    }

    [[nodiscard]] ruvia::event_loop_attachment& attachment() noexcept {
        return attachment_;
    }

    void run() {
        io_context_.restart();
        attachment_.run();
    }

    void stop() noexcept {
        io_context_.stop();
    }

private:
    asio::io_context& io_context_;
    ruvia::event_loop_attachment attachment_;
};

template <typename exercise_type>
inline void with_live_redis_repository(exercise_type exercise) {
    const auto port = ruvia::test::backend_port("RUVIA_REDIS_REPOSITORY_PORT");
    if (!port) {
        GTEST_SKIP() << "Set RUVIA_REDIS_REPOSITORY_PORT to an isolated Redis with Search";
    }

    decltype(auto) io = ruvia::test::new_test_io_context();
    redis_test_worker worker(io);
    ruvia::redis_config config;
    config.host_ = "127.0.0.1";
    config.port_ = *port;
    config.tls_.mode_ = ruvia::client_tls_mode::disabled;
    config.pool_size_per_worker_ = 1;
    ruvia::redis_client client(worker.loop(), config);
    ruvia::test::drive_backend_client(worker.attachment(), client, exercise);
}

}  // namespace redis_repository_core_tests
