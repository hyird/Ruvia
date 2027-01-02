// Consolidated Redis tour: core commands, collections, scan, pipelines,
// MULTI/EXEC transactions, Lua scripts, blocking pops, aliases, Streams
// consumer groups, Pub/Sub SSE fanout, and Redis-backed CSRF sessions.
// Requires RUVIA_ENABLE_REDIS=ON. Run ruvia_example_redis_core on port 8090.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>

#include "backend_config.h"
#include "ruvia/app.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/middleware.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_installer.h"
#include "ruvia/redis_session.h"
#include "ruvia/redis_subscription.h"
#include "ruvia/routes.h"
#include "ruvia/security_middleware.h"
#include "ruvia/session.h"
#include "ruvia/streaming.h"
#include "ruvia/worker_capability.h"

namespace ruvia::examples::redis_core_example {
using namespace ruvia;

constexpr std::string_view stream_key = "ruvia:example:stream";
constexpr std::string_view group_name = "example-readers";
constexpr std::string_view channel_name = "ruvia:example:channel";
constexpr std::string_view channel_pattern = "ruvia:example:*";

class redis_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto redis_group = r.group("/redis");
        redis_group.get("/ping", &redis_controller::ping);
        redis_group.get("/kv/:key", &redis_controller::get_value);
        redis_group.post("/kv/:key", &redis_controller::set_value);
        redis_group.post("/collections/:key", &redis_controller::collections);
        redis_group.post("/batch", &redis_controller::batch);
        redis_group.get("/blocking-pop", &redis_controller::blocking_pop);
        redis_group.get("/alias/:key", &redis_controller::alias_value);
    }

private:
    task<http_response> ping(buffered_context& c) {
        co_await redis(c).with_options({.timeout_ = std::chrono::seconds(2), .stop_token_ = c.stop_token()}).ping();
        co_return response::text(co_await redis(c).ping("hello"));
    }

    task<http_response> get_value(buffered_context& c) {
        const auto key = c.request().param("key").value_or("");
        auto r = redis(c);
        auto value = co_await r.get(key);
        if (!value) {
            co_return response::error({.status_ = http_status::not_found, .code_ = "not_found", .message_ = "key not found"});
        }
        const auto ttl = co_await r.ttl(key);
        std::string out(std::move(*value));
        out.append(" ttl_state=");
        append_decimal(out, static_cast<std::int64_t>(ttl.state()));
        out.push_back('\n');
        co_return response::text(std::move(out));
    }

    task<http_response> set_value(buffered_context& c) {
        redis_set_options opts;
        opts.expiration_ = redis_set_expiration::expires_after(std::chrono::seconds(60));
        (void)co_await redis(c).set(c.request().param("key").value_or(""), co_await c.body().read_text(), opts);
        co_return response::text("OK\n");
    }

    task<http_response> collections(buffered_context& c) {
        const std::string base(c.request().param("key").value_or(""));
        auto r = redis(c);
        (void)co_await r.hset(base + ":h", "name", "ruvia", "count", "1");
        const auto hcount = co_await r.hincr_by(base + ":h", "count", 1);
        (void)co_await r.lpush(base + ":l", "left");
        const auto popped = co_await r.lpop(base + ":l");
        (void)co_await r.sadd(base + ":s", "one");
        const auto scard = co_await r.scard(base + ":s");
        (void)co_await r.zadd(base + ":z", 1.0, "one");
        const auto zcard = co_await r.zcard(base + ":z");
        co_return response::text("h=" + std::to_string(hcount) + " l=" + popped.value_or("") + " s=" + std::to_string(scard) + " z=" + std::to_string(zcard) + '\n');
    }

    task<http_response> batch(buffered_context& c) {
        auto r = redis(c);
        auto pipe = r.pipeline();
        pipe.set("ruvia:example:p", "1").incr("ruvia:example:p").get("ruvia:example:p");
        const auto pres = co_await std::move(pipe).exec();
        if (std::ranges::any_of(pres, &redis_value::is_error)) {
            co_return response::error({.status_ = http_status::bad_gateway, .message_ = "Redis pipeline command failed"});
        }
        auto tx = r.multi();
        tx.set("ruvia:example:tx", "1").incr("ruvia:example:tx");
        const auto tres = co_await std::move(tx).exec();
        if (std::ranges::any_of(tres, &redis_value::is_error)) {
            co_return response::error({.status_ = http_status::bad_gateway, .message_ = "Redis transaction command failed"});
        }
        const std::array<std::string_view, 1> args{"hello"};
        const auto sha = co_await r.script_load("return ARGV[1]");
        const auto sres = co_await r.eval_sha(sha, {}, args);
        if (sres.is_error()) {
            co_return response::error({.status_ = http_status::bad_gateway, .message_ = "Redis script failed"});
        }
        redis_scan_options scan_opts;
        scan_opts.match_ = "ruvia:example:*";
        scan_opts.count_ = 16;
        const auto scanned = co_await r.scan(scan_opts);
        co_return response::text("pipe=" + std::to_string(pres.size()) + " tx=" + std::to_string(tres.size()) + " lua=" + std::to_string(static_cast<int>(sres.kind())) + " scan=" + std::to_string(scanned.entries().size()) + '\n');
    }

    task<http_response> blocking_pop(buffered_context& c) {
        const std::array<std::string_view, 1> keys{"ruvia:example:blocking"};
        const auto popped = co_await redis(c).blpop(keys, redis_block_wait::for_duration(std::chrono::seconds(1)));
        co_return response::text(popped ? "popped\n" : "timeout\n");
    }

    task<http_response> alias_value(buffered_context& c) {
        auto value = co_await redis(c, "cache").get(c.request().param("key").value_or(""));
        co_return response::text(value.value_or(""));
    }
};

class streams_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto streams_group = r.group("/streams");
        streams_group.post("/setup", &streams_controller::setup);
        streams_group.post("/publish", &streams_controller::publish, body_limit{4096});
        streams_group.get("/consume", &streams_controller::consume);
    }

private:
    task<http_response> setup(buffered_context& c) {
        auto created = co_await redis(c).command("XGROUP", "CREATE", stream_key, group_name, "0", "MKSTREAM");
        if (created.is_error()) {
            const auto error = created.error();
            const auto status = error == "BUSYGROUP" || error.starts_with("BUSYGROUP ") ? http_status::conflict : http_status::bad_gateway;
            co_return response::error({.status_ = status, .message_ = error});
        }
        if (!created.is_simple_string() || created.string() != "OK") {
            co_return response::error({.status_ = http_status::bad_gateway, .message_ = "Unexpected Redis XGROUP reply"});
        }
        co_return response::text(created.string());
    }

    task<http_response> publish(buffered_context& c) {
        co_return response::text(co_await redis(c).command<std::string>("XADD", stream_key, "*", "body", co_await c.body().read_text()));
    }

    task<http_response> consume(buffered_context& c) {
        auto r = redis(c).with_options({.timeout_ = std::chrono::seconds(2)});
        const std::array<redis_stream_read_view, 1> streams{{{stream_key, ">"}}};
        auto batch = co_await r.xread_group(group_name, "example-consumer", streams, {.count_ = 10, .block_ = redis_block_wait::for_duration(std::chrono::milliseconds(500))});
        if (!batch) {
            co_return response::text("no messages\n");
        }
        std::string output;
        for (const auto& stream : *batch) {
            for (const auto& entry : stream.entries()) {
                output.append(entry.id()).push_back('\n');
                for (const auto& field : entry.fields()) {
                    output.append(field.key()).append("=").append(field.value()).push_back('\n');
                }
                const auto ack = co_await r.command<std::int64_t>("XACK", stream.stream(), group_name, entry.id());
                output.append("ack=").append(std::to_string(ack)).push_back('\n');
            }
        }
        co_return response::text(std::move(output));
    }
};

class pubsub_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto pubsub_group = r.group("/pubsub");
        pubsub_group.post("/publish", &pubsub_controller::publish, body_limit{4096});
        pubsub_group.get("/events", &pubsub_controller::events);
    }

private:
    task<http_response> publish(buffered_context& c) {
        std::string out("receivers=");
        append_decimal(out, co_await redis(c).publish(channel_name, co_await c.body().read_text()));
        out.push_back('\n');
        co_return response::text(std::move(out));
    }

    task<void> events(stream_context& c) {
        auto sse = co_await c.response().stream_sse().commit();
        if (!sse) {
            co_return;
        }
        auto sub = redis(c).subscription();
        const std::array<std::string_view, 1> channels{channel_name};
        const std::array<std::string_view, 1> patterns{channel_pattern};
        co_await sub.subscribe(channels);
        co_await sub.psubscribe(patterns);
        while (auto ev = co_await sub.read()) {
            if (sse->aborted()) {
                co_return;
            }
            if (const auto* conf = ev->confirmation()) {
                const bool subbed = conf->kind() == redis_pubsub_confirmation_kind::subscribed || conf->kind() == redis_pubsub_confirmation_kind::pattern_subscribed;
                co_await sse->write({.data_ = conf->name().value_or(""), .event_ = subbed ? "subscribed" : "unsubscribed"});
            } else if (const auto* msg = ev->message()) {
                co_await sse->write({.data_ = msg->payload(), .event_ = msg->pattern() ? "pmessage" : "message"});
            }
        }
    }
};

class session_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto session_group = r.group("/session");
        session_group.get("/", &session_controller::read);
        session_group.post("/", &session_controller::write, body_limit{1024});
        session_group.post("/rotate", &session_controller::rotate);
        session_group.post("/clear", &session_controller::clear);
    }

private:
    task<http_response> read(buffered_context& c) {
        const auto& s = session(c);
        co_return response::text(s.payload().empty() ? "no preference\n" : s.payload());
    }
    task<http_response> write(buffered_context& c) {
        session(c).set_raw_payload(co_await c.body().read_text());
        co_return response::text("preference saved\n");
    }
    task<http_response> rotate(buffered_context& c) {
        session(c).regenerate();
        co_return response::text("session rotated\n");
    }
    task<http_response> clear(buffered_context& c) {
        session(c).clear();
        co_return response::text("session cleared\n");
    }
};

}  // namespace ruvia::examples::redis_core_example

int main() {
    using namespace ruvia::examples::redis_core_example;
    try {
        auto& app = ruvia::app();
        app.load_dotenv();
        const example::environment env(&app.env());
        auto config = example::redis_config(env);
        config.blocking_pool_size_per_worker_ = 2;
        // Publish both aliases together, keeping the previous catalog on failure.
        app.install([&config](ruvia::worker_capability_catalog& catalog) {
            catalog.install(ruvia::use_redis(config)).install(ruvia::use_redis({.alias_ = "cache", .config_ = config}));
        }).controller<redis_controller>()
            .controller<streams_controller>()
            .controller<pubsub_controller>()
            .controller<session_controller>()
            .use_at({.prefix_ = "/session"}, ruvia::session_middleware(ruvia::redis_session_store_resolver(), ruvia::session_config{}))
            .use_at<ruvia::csrf_middleware>({.prefix_ = "/session"}, ruvia::csrf_config{.secret_ = ruvia::csrf_config::generate_secret()})
            .append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = env.get<std::uint16_t>("RUVIA_PORT").value_or(8090)}})
            .set_workers({.worker_count_ = env.get<std::uint32_t>("RUVIA_WORKERS").value_or(2), .process_signal_handlers_ = ruvia::process_signal_handler_policy::install})
            .run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
