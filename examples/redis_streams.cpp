// Redis Streams consumer groups and the generic command escape hatch.
// Requires RUVIA_ENABLE_REDIS=ON and Redis configured with RUVIA_REDIS_* below.
// Run ruvia_example_redis_streams, then POST /streams/setup once on port 8095.
// POST /streams/publish with a text body; GET /streams/consume prints and ACKs it.
// An idle read waits at most 500 ms and returns "no messages". Setup deliberately
// reports an existing group instead of deleting somebody else's stream/group.
// Demo data stays under ruvia:example:stream; use a disposable Redis database.
// backend_config.h backend_tls() reads RUVIA_REDIS_TLS/CA/CERT/KEY for Redis transport.

#include <array>
#include <chrono>
#include <exception>
#include <iostream>
#include <string>

#include "backend_config.h"
#include "ruvia/app.h"
#include "ruvia/controller.h"
#include "ruvia/middleware.h"
#include "ruvia/redis_executor.h"

namespace ruvia::examples::redis_streams_example {

constexpr std::string_view stream_key = "ruvia:example:stream";
constexpr std::string_view group_name = "example-readers";

class streams_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/streams")
    RUVIA_ROUTES_BEGIN(streams_controller)
    RUVIA_POST("/setup", setup);
    RUVIA_POST("/publish", publish, ruvia::body_limit<4096>);
    RUVIA_GET("/consume", consume);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> setup(ruvia::context& c) {
        // Commands without a typed convenience API still use the same bounded
        // pool, cancellation token, owning standard results, and error handling.
        auto created = co_await ruvia::redis(c).command("XGROUP", "CREATE", stream_key, group_name, "0", "MKSTREAM");
        // command() returns Redis error replies as values; BUSYGROUP means the
        // group already exists and is reported, never recreated.
        if (created.is_error()) {
            if (created.error().starts_with("BUSYGROUP")) {
                co_return c.error_response({.status_ = ruvia::http_status::conflict, .message_ = "consumer group already exists"});
            }
            co_return c.error_response({.status_ = ruvia::http_status::bad_gateway, .message_ = "consumer group setup failed"});
        }
        co_return c.text(created.string());
    }

    ruvia::task<ruvia::http_response> publish(ruvia::context& c) {
        const auto body = co_await c.read_body_text_view();
        auto result_value = co_await ruvia::redis(c).command("XADD", stream_key, "*", "body", body);
        co_return c.text(result_value.string());
    }

    ruvia::task<ruvia::http_response> consume(ruvia::context& c) {
        auto redis = ruvia::redis(c).with_options({.timeout_ = std::chrono::seconds(2)});
        // ">" requests never-delivered entries. A real consumer also reclaims
        // abandoned pending work (XAUTOCLAIM) and makes its effects idempotent.
        const std::array<ruvia::redis_stream_read_view, 1> streams{{{stream_key, ">"}}};
        auto result_value = co_await redis.xread_group(group_name, "example-consumer", streams, {.count_ = 10, .block_ = ruvia::redis_block_wait::for_duration(std::chrono::milliseconds(500))});
        if (!result_value) {
            co_return c.text("no messages\n");
        }
        std::string output;
        for (const auto& stream : *result_value) {
            for (const auto& entry : stream.entries()) {
                output.append(entry.id()).append("\n");
                for (const auto& field : entry.fields()) {
                    output.append(field.key()).append("=").append(field.value()).append("\n");
                }
                // ACK only after processing succeeds. A cancelled request or
                // failed command leaves the entry pending for recovery.
                auto ack = co_await redis.command("XACK", stream.stream(), group_name, entry.id());
                output.append("ack=").append(std::to_string(ack.integer())).append("\n");
            }
        }
        co_return c.text(std::move(output));
    }
};

}  // namespace ruvia::examples::redis_streams_example

int main() {
    try {
        auto& app = ruvia::app();
        app.load_dotenv();
        const example::environment env_value(&app.env());
        auto config = example::redis_config(env_value);
        // Blocking readers do not occupy ordinary command connections.
        config.blocking_pool_size_per_worker_ = 2;
        app.install(ruvia::use_redis(config))
            .set_workers({.process_signal_handlers_ = ruvia::process_signal_handler_policy::install})
            .append_listener({.address_ = "127.0.0.1", .http_ = 8095})
            .run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
