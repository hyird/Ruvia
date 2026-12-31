#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <system_error>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

#include "ruvia/context.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_pool.h"

namespace ruvia::test {

template <typename client_type, typename config_type, typename install_type, typename command_type>
void check_backend_handler_deadline(const config_type& config, install_type install, command_type command) {
    using namespace std::chrono_literals;
    worker_pool pool({.worker_count_ = 1});
    auto loop = pool.worker(0);
    client_type client(loop, config);
    pool.start();
    loop.submit(client.connect()).take_value().take_value();
    {
        std::array<std::error_code, 2> errors{};
        test_app app(loop);
        install(app, client);
        app.set_server_config({.handler_timeout_ = 10ms}).on_not_found([command, &errors](context& c) -> task<http_response> {
            stop_source user;
            const operation_options options{.timeout_ = 5s, .stop_token_ = user.token()};
            std::array commands{command(c, "default", options), command(c, "borrowed", options)};
            // Model synchronous work: do not yield to the request timer. Both cold
            // commands must see the original deadline even before cancellation runs.
            std::this_thread::sleep_until(c.worker_services().handler_deadline().deadline().value());
            for (std::size_t i = 0; i < commands.size(); ++i) {
                try {
                    (void)co_await std::move(commands[i]);
                } catch (const std::system_error& error) {
                    errors[i] = error.code();
                }
            }
            co_return response::text("late response");
        });
        const auto response = app.dispatch(test_request::get("/deadline"));
        EXPECT_EQ(response.status(), http_status::service_unavailable);
        EXPECT_EQ(errors[0], std::errc::timed_out) << "registered";
        EXPECT_EQ(errors[1], std::errc::timed_out) << "borrowed";
    }
    loop.submit(client.shutdown()).take_value().take_value();
    pool.join();
}

}  // namespace ruvia::test
